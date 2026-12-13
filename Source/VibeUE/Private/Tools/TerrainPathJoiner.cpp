// Copyright Buckley Builds LLC 2026 All Rights Reserved.
//
// TerrainPathJoiner.cpp
// Joins the line fragments that get_water_features and get_map_features return (tile cuts, tile overlaps, reversed
// copies) into ordered paths. No network: it works on the projected ue5_points of a features document. (#762)
//
// The result never depends on the order of the features in the document: fragments are sorted by their geometry
// before anything is decided, and every later choice is made in that order.
//
//   1. Fragments of one kind (waterways, roads, ...) are processed together. Two fragments are compatible when their
//      class and grade (ground, bridge, tunnel) are the same.
//   2. A fragment that lies on other compatible fragments along its whole length is a duplicate: left out, and listed.
//   3. Ends that meet within the tolerance form a cluster. So do two ends that run along each other (a tile overlap).
//      A cluster with exactly two ends of one compatibility key joins them; three or more is a branch and joins
//      nothing. An end that lies on the inside of another fragment is a tee, never a join.
//   4. Path points are source vertices. An overlap is trimmed from one of its two fragments; nothing is added
//      across a gap.

#include "Tools/TerrainDataInternal.h"

#include "Algo/Sort.h"
#include "Dom/JsonValue.h"
#include "Misc/CString.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Templates/Tuple.h"

namespace VibeUE::Terrain
{
namespace PathJoin
{
using FJsonValues = TArray<TSharedPtr<FJsonValue>>;

constexpr double DefaultToleranceCm = 100.0;
static const double Unlimited = TNumericLimits<double>::Max();

struct FLine
{
	FString Id, TileId, Name, Class, Grade, Key;
	int32 Index = 0;        // position in its source array
	int32 SourceCount = 0;  // vertices in the source feature
	TArray<FVector2D> Pts;  // consecutive equal vertices merged
	TArray<int32> Src;      // source vertex of each point
	TArray<double> Cum;     // distance along the line at each point
	double Length = 0.0;
	FVector2D Min = FVector2D::ZeroVector;
	FVector2D Max = FVector2D::ZeroVector;
	bool bForward = true;   // the stored direction starts at the smaller end point (x, then y)
	bool bAlive = true;
	int32 Lo = 0, Hi = 0;   // points kept after overlap trimming
	int32 Path = INDEX_NONE, Segment = INDEX_NONE;
};

struct FSegment
{
	int32 Line = 0;
	bool bReversed = false;
	int32 FirstPoint = 0, LastPoint = 0;
	double StartCm = 0.0, EndCm = 0.0;
	bool bJoined = false, bOverlap = false;
	double JoinDistance = 0.0;
};

struct FPath
{
	TArray<TPair<int32, bool>> Chain;   // line, reversed
	bool bClosed = false;
	const TCHAR* Orientation = TEXT("source");
	TArray<FVector2D> Pts;
	TArray<double> Cum;
	double Length = 0.0;
	TArray<FSegment> Segments;
};

struct FHit
{
	int32 Host = 0;
	double Arc = 0.0, Distance = 0.0;
};

struct FLink
{
	int32 Other = INDEX_NONE;
	bool bOverlap = false;
	bool bKeeps = false;    // this end keeps its vertices in an overlap, the other is trimmed
	double Distance = 0.0;
};

struct FCluster
{
	TArray<int32> Members;      // ends: 2 * line + (0 start, 1 end)
	TArray<FString> Ambiguous;
	TArray<FHit> Tees;          // fragments this cluster's ends lie on
	bool bBranch = false;
	int32 KeyCount = 0;
	int32 Node = INDEX_NONE;
};

struct FKind
{
	FString Name;
	TArray<FLine> Lines;        // usable lines in canonical order: the index is the rank
	TArray<FPath> Paths;
	TArray<FLink> Links;        // per end
	TArray<FCluster> Clusters;
	int32 Base = 0;             // id of the first path
	double Tolerance = 0.0;
};

struct FOutput
{
	FJsonValues Paths, Nodes, Gaps, Duplicates, Skipped;
	TSharedRef<FJsonObject> Kinds = MakeShared<FJsonObject>();
};

static int32 ComparePoints(const FVector2D& A, const FVector2D& B)
{
	if (A.X != B.X) return A.X < B.X ? -1 : 1;
	if (A.Y != B.Y) return A.Y < B.Y ? -1 : 1;
	return 0;
}

static bool PointsNear(const FVector2D& A, const FVector2D& B, double Radius)
{
	return FVector2D::DistSquared(A, B) <= Radius * Radius;
}

// The closest point of a polyline no farther than Radius. The first minimum wins.
static bool ClosestOnPolyline(const TArray<FVector2D>& Pts, const TArray<double>& Cum, const FVector2D& P, double Radius,
	double& OutDistance, double& OutArc, FVector2D* OutPoint = nullptr)
{
	const bool bLimited = Radius < Unlimited;
	double Best = bLimited ? Radius * Radius : Unlimited;
	bool bFound = false;
	for (int32 I = 0; I + 1 < Pts.Num(); ++I)
	{
		const FVector2D& A = Pts[I];
		const FVector2D& B = Pts[I + 1];
		if (bLimited && (FMath::Min(A.X, B.X) - Radius > P.X || FMath::Max(A.X, B.X) + Radius < P.X ||
			FMath::Min(A.Y, B.Y) - Radius > P.Y || FMath::Max(A.Y, B.Y) + Radius < P.Y))
			continue;
		const FVector2D Step = B - A;
		const double Squared = Step.SizeSquared();
		const double T = Squared > 0.0 ? FMath::Clamp(FVector2D::DotProduct(P - A, Step) / Squared, 0.0, 1.0) : 0.0;
		const FVector2D Q = A + Step * T;
		const double D = FVector2D::DistSquared(P, Q);
		if (bFound ? D < Best : D <= Best)
		{
			Best = D;
			bFound = true;
			OutArc = Cum[I] + T * (Cum[I + 1] - Cum[I]);
			if (OutPoint) *OutPoint = Q;
		}
	}
	if (bFound) OutDistance = FMath::Sqrt(Best);
	return bFound;
}

static bool LineNear(const FLine& Line, const FVector2D& P, double Radius, double* OutDistance = nullptr,
	double* OutArc = nullptr, FVector2D* OutPoint = nullptr)
{
	if (P.X < Line.Min.X - Radius || P.X > Line.Max.X + Radius || P.Y < Line.Min.Y - Radius || P.Y > Line.Max.Y + Radius)
		return false;
	double Distance = 0.0, Arc = 0.0;
	if (!ClosestOnPolyline(Line.Pts, Line.Cum, P, Radius, Distance, Arc, OutPoint)) return false;
	if (OutDistance) *OutDistance = Distance;
	if (OutArc) *OutArc = Arc;
	return true;
}

static void FinishLine(FLine& Line, const TArray<FVector2D>& Source)
{
	Line.SourceCount = Source.Num();
	for (int32 I = 0; I < Source.Num(); ++I)
	{
		if (Line.Pts.Num() && Line.Pts.Last() == Source[I]) continue;
		Line.Pts.Add(Source[I]);
		Line.Src.Add(I);
	}
	Line.Cum.Add(0.0);
	for (int32 I = 1; I < Line.Pts.Num(); ++I)
		Line.Cum.Add(Line.Cum.Last() + FVector2D::Distance(Line.Pts[I - 1], Line.Pts[I]));
	Line.Length = Line.Cum.Last();
	if (Line.Pts.Num())
	{
		Line.Min = Line.Max = Line.Pts[0];
		for (const FVector2D& P : Line.Pts)
		{
			Line.Min = FVector2D::Min(Line.Min, P);
			Line.Max = FVector2D::Max(Line.Max, P);
		}
		Line.bForward = ComparePoints(Line.Pts[0], Line.Pts.Last()) <= 0;
	}
	Line.Hi = Line.Pts.Num() - 1;
	Line.Key = (Line.Class + TEXT("|") + Line.Grade).ToLower();
}

// The order every decision is made in: by key, then by geometry read from the smaller end point. Among equal
// geometry a fragment stored in that direction comes first, then the feature id, and only then the input position.
static bool LineBefore(const FLine& A, const FLine& B)
{
	if (const int32 C = A.Key.Compare(B.Key, ESearchCase::CaseSensitive)) return C < 0;
	const int32 N = A.Pts.Num(), M = B.Pts.Num();
	auto At = [](const FLine& L, int32 I) -> const FVector2D& { return L.bForward ? L.Pts[I] : L.Pts[L.Pts.Num() - 1 - I]; };
	if (const int32 C = ComparePoints(At(A, 0), At(B, 0))) return C < 0;
	if (const int32 C = ComparePoints(At(A, N - 1), At(B, M - 1))) return C < 0;
	if (N != M) return N < M;
	for (int32 I = 0; I < N; ++I)
		if (const int32 C = ComparePoints(At(A, I), At(B, I))) return C < 0;
	if (A.bForward != B.bForward) return A.bForward;
	if (const int32 C = A.Id.Compare(B.Id, ESearchCase::CaseSensitive)) return C < 0;
	return A.Index < B.Index;
}

static TSharedRef<FJsonObject> PointJson(const FVector2D& P)
{
	TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	Json->SetNumberField(TEXT("x"), P.X);
	Json->SetNumberField(TEXT("y"), P.Y);
	Json->SetNumberField(TEXT("z"), 0.0);
	return Json;
}

static TSharedRef<FJsonObject> FeatureJson(const FString& Kind, const FLine& Line, bool bWithKind)
{
	TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	if (bWithKind) Json->SetStringField(TEXT("kind"), Kind);
	Json->SetNumberField(TEXT("feature_index"), Line.Index);
	if (!Line.Id.IsEmpty()) Json->SetStringField(TEXT("feature_id"), Line.Id);
	if (!Line.TileId.IsEmpty()) Json->SetStringField(TEXT("tile_id"), Line.TileId);
	return Json;
}

static double SegmentLength(const FLine& Line)
{
	return Line.Cum[Line.Hi] - Line.Cum[Line.Lo];
}

static void BuildPathPoints(FKind& Kind, FPath& Path)
{
	const TArray<FLine>& Lines = Kind.Lines;
	for (int32 C = 0; C < Path.Chain.Num(); ++C)
	{
		const int32 LineIndex = Path.Chain[C].Key;
		const bool bReversed = Path.Chain[C].Value;
		const FLine& Line = Lines[LineIndex];
		FSegment Segment;
		Segment.Line = LineIndex;
		Segment.bReversed = bReversed;
		Segment.FirstPoint = Path.Pts.Num();
		const int32 Count = Line.Hi - Line.Lo + 1;
		for (int32 N = 0; N < Count; ++N)
		{
			const FVector2D& P = Line.Pts[bReversed ? Line.Hi - N : Line.Lo + N];
			// Two fragments that end on the same vertex share it.
			if (N == 0 && C > 0 && Path.Pts.Num() && Path.Pts.Last() == P)
			{
				Segment.FirstPoint = Path.Pts.Num() - 1;
				continue;
			}
			Path.Pts.Add(P);
		}
		Segment.LastPoint = Path.Pts.Num() - 1;
		if (C > 0)
		{
			const FLink& Link = Kind.Links[2 * LineIndex + (bReversed ? 1 : 0)];
			Segment.bJoined = true;
			Segment.bOverlap = Link.bOverlap;
			Segment.JoinDistance = Link.Distance;
		}
		Path.Segments.Add(Segment);
	}
	Path.Cum.Add(0.0);
	for (int32 I = 1; I < Path.Pts.Num(); ++I)
		Path.Cum.Add(Path.Cum.Last() + FVector2D::Distance(Path.Pts[I - 1], Path.Pts[I]));
	Path.Length = Path.Cum.Last();
	for (FSegment& Segment : Path.Segments)
	{
		Segment.StartCm = Path.Cum[Segment.FirstPoint];
		Segment.EndCm = Path.Cum[Segment.LastPoint];
	}
}

// A path takes the direction of most of its fragments by length. On a tie an open path starts at its smaller end
// point (west first), a closed one with its first fragment as stored.
static void OrientPath(const FKind& Kind, FPath& Path)
{
	const TArray<FLine>& Lines = Kind.Lines;
	double Forward = 0.0, Reverse = 0.0;
	for (const TPair<int32, bool>& Link : Path.Chain)
		(Link.Value ? Reverse : Forward) += SegmentLength(Lines[Link.Key]);
	const double Epsilon = 1e-9 * FMath::Max3(Forward, Reverse, 1.0);
	bool bFlip = false;
	if (Reverse > Forward + Epsilon)
	{
		bFlip = true;
		Path.Orientation = Forward > 0.0 ? TEXT("majority") : TEXT("source");
	}
	else if (Forward > Reverse + Epsilon)
	{
		Path.Orientation = Reverse > 0.0 ? TEXT("majority") : TEXT("source");
	}
	else if (Path.bClosed)
	{
		Path.Orientation = TEXT("first_fragment");
	}
	else
	{
		Path.Orientation = TEXT("west_to_east");
		const FLine& First = Lines[Path.Chain[0].Key];
		const FLine& Last = Lines[Path.Chain.Last().Key];
		const FVector2D& Start = First.Pts[Path.Chain[0].Value ? First.Hi : First.Lo];
		const FVector2D& End = Last.Pts[Path.Chain.Last().Value ? Last.Lo : Last.Hi];
		bFlip = ComparePoints(End, Start) < 0;
	}
	if (!bFlip) return;
	TArray<TPair<int32, bool>> Flipped;
	for (int32 I = Path.Chain.Num() - 1; I >= 0; --I)
		Flipped.Add(TPair<int32, bool>(Path.Chain[I].Key, !Path.Chain[I].Value));
	if (Path.bClosed)
	{
		int32 Low = 0;
		for (int32 I = 1; I < Flipped.Num(); ++I)
			if (Flipped[I].Key < Flipped[Low].Key) Low = I;
		TArray<TPair<int32, bool>> Rotated;
		for (int32 I = 0; I < Flipped.Num(); ++I) Rotated.Add(Flipped[(Low + I) % Flipped.Num()]);
		Flipped = MoveTemp(Rotated);
	}
	Path.Chain = MoveTemp(Flipped);
}

static bool PathBefore(const FPath& A, const FPath& B)
{
	if (A.Length != B.Length) return A.Length > B.Length;
	if (const int32 C = ComparePoints(A.Pts[0], B.Pts[0])) return C < 0;
	if (const int32 C = ComparePoints(A.Pts.Last(), B.Pts.Last())) return C < 0;
	if (A.Pts.Num() != B.Pts.Num()) return A.Pts.Num() < B.Pts.Num();
	for (int32 I = 0; I < A.Pts.Num(); ++I)
		if (const int32 C = ComparePoints(A.Pts[I], B.Pts[I])) return C < 0;
	return A.Chain[0].Key < B.Chain[0].Key;
}

// Distance along its path of a place on a line (clamped to the part of the line the path uses).
static double StationOf(const FKind& Kind, int32 LineIndex, double Arc)
{
	const FLine& Line = Kind.Lines[LineIndex];
	const FSegment& Segment = Kind.Paths[Line.Path].Segments[Line.Segment];
	const double A = FMath::Clamp(Arc, Line.Cum[Line.Lo], Line.Cum[Line.Hi]);
	return Segment.StartCm + (Segment.bReversed ? Line.Cum[Line.Hi] - A : A - Line.Cum[Line.Lo]);
}

static double EndStation(const FKind& Kind, int32 End)
{
	const FLine& Line = Kind.Lines[End / 2];
	return StationOf(Kind, End / 2, (End & 1) ? Line.Cum[Line.Hi] : Line.Cum[Line.Lo]);
}

// 0: the end is inside its path (joined) or the path is closed. 1: it is the path's start. 2: its end.
static int32 PathEndOf(const FKind& Kind, int32 End)
{
	const FLine& Line = Kind.Lines[End / 2];
	const FPath& Path = Kind.Paths[Line.Path];
	if (Path.bClosed || Kind.Links[End].Other != INDEX_NONE) return 0;
	const bool bStart = Path.Segments[Line.Segment].bReversed ? (End & 1) == 1 : (End & 1) == 0;
	return bStart ? 1 : 2;
}

static TSharedRef<FJsonObject> PathEndJson(const FKind& Kind, int32 End, int32 Which)
{
	TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	Json->SetNumberField(TEXT("path"), Kind.Base + Kind.Lines[End / 2].Path);
	Json->SetStringField(TEXT("end"), Which == 1 ? TEXT("start") : TEXT("end"));
	return Json;
}

// An end of each of two fragments lies on the other: they meet end to end or overlap, so the join rules connect them.
static bool FragmentsMeet(const FLine& A, const FLine& B, double Tol)
{
	return (LineNear(B, A.Pts[0], Tol) || LineNear(B, A.Pts.Last(), Tol)) && (LineNear(A, B.Pts[0], Tol) || LineNear(A, B.Pts.Last(), Tol));
}

// Follows a fragment from A to B over the fragments that cover it. Carriers are the covering fragments the walk can
// be on at A; the result is those it can be on at B (none: the cover breaks between the two). The walk changes
// fragment only at a point both cover, and only between two that meet. Without this a short fragment that is the
// only link between two others would count as their copy, and the link would be lost.
static TArray<int32> FollowCover(const TArray<FLine>& Lines, const TArray<int32>& Others, double Tol,
	const FVector2D& A, const TArray<int32>& Carriers, const FVector2D& B)
{
	TArray<int32> Cover, Reached;
	for (const int32 J : Others)
		if (LineNear(Lines[J], B, Tol)) Cover.Add(J);
	for (const int32 J : Cover)
		if (Carriers.Contains(J)) Reached.Add(J);
	if (Reached.Num())
	{
		for (int32 N = 0; N < Reached.Num(); ++N)
			for (const int32 J : Cover)
				if (!Reached.Contains(J) && FragmentsMeet(Lines[Reached[N]], Lines[J], Tol)) Reached.Add(J);
		return Reached;
	}
	if (Cover.IsEmpty() || FVector2D::DistSquared(A, B) <= FMath::Square(FMath::Max(0.25 * Tol, 0.01))) return Reached;
	const FVector2D Mid = (A + B) * 0.5;
	const TArray<int32> AtMid = FollowCover(Lines, Others, Tol, A, Carriers, Mid);
	return AtMid.IsEmpty() ? AtMid : FollowCover(Lines, Others, Tol, Mid, AtMid, B);
}

static void JoinKind(FKind& Kind, TArray<FLine>& Input, FOutput& Out)
{
	const double Tol = Kind.Tolerance;
	const double GapRadius = FMath::Max(10.0 * Tol, 1000.0);
	TArray<FLine>& Lines = Kind.Lines;
	const int32 InputCount = Input.Num();
	int32 SkippedCount = 0;
	for (FLine& Line : Input)
	{
		const TCHAR* Why = Line.Pts.Num() < 2 ? TEXT("fewer than two distinct points")
			: (Line.Length <= Tol ? TEXT("shorter than the join tolerance") : nullptr);
		if (!Why)
		{
			Lines.Add(MoveTemp(Line));
			continue;
		}
		TSharedRef<FJsonObject> Json = FeatureJson(Kind.Name, Line, true);
		Json->SetStringField(TEXT("reason"), Why);
		Out.Skipped.Add(MakeShared<FJsonValueObject>(Json));
		++SkippedCount;
	}
	Algo::Sort(Lines, LineBefore);
	const int32 Count = Lines.Num();

	// --- Duplicates: every vertex and segment midpoint lies on one other compatible fragment, or on several that
	// meet each other along it (FollowCover). Shortest first, so the longer of two copies stays; of two
	// equal copies the one later in canonical order goes.
	struct FDuplicate
	{
		int32 Line = 0;
		TArray<int32> Cover;
		int32 Reversed = INDEX_NONE;
	};
	TArray<FDuplicate> Duplicates;
	{
		TArray<int32> Order;
		for (int32 I = 0; I < Count; ++I) Order.Add(I);
		Algo::Sort(Order, [&Lines](int32 A, int32 B)
		{
			const int64 LengthA = FMath::RoundToInt64(Lines[A].Length * 1000.0);
			const int64 LengthB = FMath::RoundToInt64(Lines[B].Length * 1000.0);
			return LengthA != LengthB ? LengthA < LengthB : A > B;
		});
		for (const int32 I : Order)
		{
			FLine& Line = Lines[I];
			TArray<int32> Others;
			for (int32 J = 0; J < Count; ++J)
			{
				const FLine& Other = Lines[J];
				if (J != I && Other.bAlive && Other.Key == Line.Key && Other.Min.X - Tol <= Line.Max.X && Other.Max.X + Tol >= Line.Min.X &&
					Other.Min.Y - Tol <= Line.Max.Y && Other.Max.Y + Tol >= Line.Min.Y)
					Others.Add(J);
			}
			auto CoveredBy = [&Lines, &Others, Tol](const FVector2D& P)
			{
				for (const int32 J : Others)
					if (LineNear(Lines[J], P, Tol)) return J;
				return int32(INDEX_NONE);
			};
			if (Others.IsEmpty() || CoveredBy(Line.Pts[0]) == INDEX_NONE || CoveredBy(Line.Pts.Last()) == INDEX_NONE) continue;
			TArray<FVector2D> Tests;
			for (int32 P = 0; P < Line.Pts.Num(); ++P)
			{
				Tests.Add(Line.Pts[P]);
				if (P + 1 < Line.Pts.Num()) Tests.Add((Line.Pts[P] + Line.Pts[P + 1]) * 0.5);
			}
			FDuplicate Duplicate;
			Duplicate.Line = I;
			for (const int32 J : Others)
			{
				bool bAll = true;
				for (const FVector2D& Test : Tests)
					if (!LineNear(Lines[J], Test, Tol)) { bAll = false; break; }
				if (bAll) { Duplicate.Cover.Add(J); break; }
			}
			if (Duplicate.Cover.IsEmpty())
			{
				TArray<int32> Carriers;
				for (const int32 J : Others)
					if (LineNear(Lines[J], Tests[0], Tol)) Carriers.Add(J);
				for (int32 T = 1; T < Tests.Num() && Carriers.Num(); ++T)
				{
					Duplicate.Cover.AddUnique(Carriers[0]);
					Carriers = FollowCover(Lines, Others, Tol, Tests[T - 1], Carriers, Tests[T]);
				}
				if (Carriers.IsEmpty()) continue;
				Duplicate.Cover.AddUnique(Carriers[0]);
				Duplicate.Cover.Sort();
			}
			else
			{
				double First = 0.0, Last = 0.0;
				LineNear(Lines[Duplicate.Cover[0]], Line.Pts[0], Tol, nullptr, &First);
				LineNear(Lines[Duplicate.Cover[0]], Line.Pts.Last(), Tol, nullptr, &Last);
				Duplicate.Reversed = First > Last ? 1 : 0;
			}
			Line.bAlive = false;
			Duplicates.Add(MoveTemp(Duplicate));
		}
		Algo::Sort(Duplicates, [](const FDuplicate& A, const FDuplicate& B) { return A.Line < B.Line; });
	}

	// --- Ends. End E belongs to line E / 2; E & 1 is 0 for its start, 1 for its end.
	const int32 EndCount = 2 * Count;
	auto EndPoint = [&Lines](int32 End) -> const FVector2D&
	{
		const FLine& Line = Lines[End / 2];
		return (End & 1) ? Line.Pts.Last() : Line.Pts[0];
	};
	TArray<int32> Parent;
	for (int32 E = 0; E < EndCount; ++E) Parent.Add(E);
	auto Find = [&Parent](int32 X)
	{
		while (Parent[X] != X)
		{
			Parent[X] = Parent[Parent[X]];
			X = Parent[X];
		}
		return X;
	};
	auto Union = [&Parent, &Find](int32 A, int32 B)
	{
		A = Find(A);
		B = Find(B);
		if (A != B) Parent[FMath::Max(A, B)] = FMath::Min(A, B);
	};
	{
		TArray<int32> ByX;
		for (int32 E = 0; E < EndCount; ++E)
			if (Lines[E / 2].bAlive) ByX.Add(E);
		Algo::Sort(ByX, [&EndPoint](int32 A, int32 B)
		{
			const double XA = EndPoint(A).X, XB = EndPoint(B).X;
			return XA != XB ? XA < XB : A < B;
		});
		for (int32 A = 0; A < ByX.Num(); ++A)
		{
			const FVector2D& PA = EndPoint(ByX[A]);
			for (int32 B = A + 1; B < ByX.Num(); ++B)
			{
				const FVector2D& PB = EndPoint(ByX[B]);
				if (PB.X - PA.X > Tol) break;
				if (PointsNear(PA, PB, Tol)) Union(ByX[A], ByX[B]);
			}
		}
	}

	// --- Hits: an end that lies on the inside of another fragment (not within the tolerance of its ends).
	TArray<TArray<FHit>> Hits;
	Hits.SetNum(EndCount);
	for (int32 E = 0; E < EndCount; ++E)
	{
		if (!Lines[E / 2].bAlive) continue;
		const FVector2D& P = EndPoint(E);
		for (int32 J = 0; J < Count; ++J)
		{
			const FLine& Host = Lines[J];
			FHit Hit;
			Hit.Host = J;
			if (J == E / 2 || !Host.bAlive || !LineNear(Host, P, Tol, &Hit.Distance, &Hit.Arc)) continue;
			if (PointsNear(P, Host.Pts[0], Tol) || PointsNear(P, Host.Pts.Last(), Tol)) continue;
			Hits[E].Add(Hit);
		}
	}
	auto FindHit = [&Hits](int32 End, int32 Host) -> const FHit*
	{
		for (const FHit& Hit : Hits[End])
			if (Hit.Host == Host) return &Hit;
		return nullptr;
	};

	// --- Overlaps: an end of A lies on B, an end of B lies on A, and between the two both run along each other.
	struct FOverlap
	{
		int32 A = 0, B = 0;
		double Distance = 0.0;
	};
	TArray<FOverlap> Overlaps;
	auto RunsAlong = [&Lines, Tol](int32 A, double From, double To, int32 B)
	{
		const FLine& Line = Lines[A];
		for (int32 P = 0; P < Line.Pts.Num(); ++P)
			if (Line.Cum[P] >= From && Line.Cum[P] <= To && !LineNear(Lines[B], Line.Pts[P], Tol)) return false;
		return true;
	};
	for (int32 E = 0; E < EndCount; ++E)
	{
		const int32 I = E / 2;
		for (const FHit& Hit : Hits[E])
		{
			const int32 J = Hit.Host;
			if (J < I || Lines[J].Key != Lines[I].Key) continue;
			for (int32 Side = 0; Side < 2; ++Side)
			{
				const int32 Other = 2 * J + Side;
				const FHit* Back = FindHit(Other, I);
				if (!Back) continue;
				const bool bOnI = (E & 1) ? RunsAlong(I, Back->Arc, Lines[I].Length, J) : RunsAlong(I, 0.0, Back->Arc, J);
				const bool bOnJ = bOnI && (Side ? RunsAlong(J, Hit.Arc, Lines[J].Length, I) : RunsAlong(J, 0.0, Hit.Arc, I));
				if (!bOnJ) continue;
				FOverlap Overlap;
				Overlap.A = E;
				Overlap.B = Other;
				Overlap.Distance = FMath::Max(Hit.Distance, Back->Distance);
				Overlaps.Add(Overlap);
				Union(E, Other);
				break;
			}
		}
	}
	auto FindOverlap = [&Overlaps](int32 A, int32 B) -> const FOverlap*
	{
		for (const FOverlap& Overlap : Overlaps)
			if ((Overlap.A == A && Overlap.B == B) || (Overlap.A == B && Overlap.B == A)) return &Overlap;
		return nullptr;
	};

	// --- Clusters, in the order of their first end.
	TArray<int32> ClusterOf;
	ClusterOf.Init(INDEX_NONE, EndCount);
	{
		TMap<int32, int32> ByRoot;
		for (int32 E = 0; E < EndCount; ++E)
		{
			if (!Lines[E / 2].bAlive) continue;
			const int32 Root = Find(E);
			int32 Index = ByRoot.FindRef(Root) - 1;
			if (Index < 0)
			{
				Index = Kind.Clusters.AddDefaulted();
				ByRoot.Add(Root, Index + 1);
			}
			Kind.Clusters[Index].Members.Add(E);
			ClusterOf[E] = Index;
		}
	}

	// --- Links: exactly two ends of one key in a cluster.
	Kind.Links.SetNum(EndCount);
	for (FCluster& Cluster : Kind.Clusters)
	{
		TArray<FString> Keys;
		for (const int32 E : Cluster.Members) Keys.AddUnique(Lines[E / 2].Key);
		Algo::Sort(Keys, [](const FString& A, const FString& B) { return A.Compare(B, ESearchCase::CaseSensitive) < 0; });
		Cluster.KeyCount = Keys.Num();
		for (const FString& Key : Keys)
		{
			TArray<int32> Group;
			for (const int32 E : Cluster.Members)
				if (Lines[E / 2].Key == Key) Group.Add(E);
			if (Group.Num() >= 3)
			{
				Cluster.bBranch = true;
				bool bOverlapping = false;
				for (const FOverlap& Overlap : Overlaps)
					bOverlapping |= Group.Contains(Overlap.A) && Group.Contains(Overlap.B);
				if (bOverlapping) Cluster.Ambiguous.Add(TEXT("more than two overlapping fragments end here: none joined"));
			}
			else if (Group.Num() == 2)
			{
				FLink Link;
				if (const FOverlap* Overlap = FindOverlap(Group[0], Group[1]))
				{
					Link.bOverlap = true;
					Link.Distance = Overlap->Distance;
				}
				else
				{
					Link.Distance = FVector2D::Distance(EndPoint(Group[0]), EndPoint(Group[1]));
					if (Link.Distance > Tol)
						Cluster.Ambiguous.Add(FString::Printf(TEXT("two ends %.1f cm apart were joined through another end between them"), Link.Distance));
					// An overlap shorter than the tolerance: each end lies a little way along the other fragment. Kept
					// as they are, the path would step back by that much at the joint, so it is trimmed like any overlap.
					double Depth[2] = {0.0, 0.0}, Off[2] = {0.0, 0.0};
					for (int32 Side = 0; Side < 2 && Group[0] / 2 != Group[1] / 2; ++Side)
					{
						const FLine& Other = Lines[Group[1 - Side] / 2];
						double Arc = 0.0;
						ClosestOnPolyline(Other.Pts, Other.Cum, EndPoint(Group[Side]), Unlimited, Off[Side], Arc);
						Depth[Side] = (Group[1 - Side] & 1) ? Other.Length - Arc : Arc;
					}
					if (FMath::Min(Depth[0], Depth[1]) > 0.001 && FMath::Max(Depth[0], Depth[1]) <= 2.0 * Tol)
					{
						Link.bOverlap = true;
						Link.Distance = FMath::Max(Off[0], Off[1]);
					}
				}
				Link.Other = Group[1];
				Kind.Links[Group[0]] = Link;
				Link.Other = Group[0];
				Kind.Links[Group[1]] = Link;
				// In an overlap the fragment earlier in canonical order keeps its vertices.
				if (Link.bOverlap) Kind.Links[FMath::Min(Group[0], Group[1])].bKeeps = true;
			}
		}
	}

	// --- Overlap trimming. The trimmed fragment loses the vertices that lie along the keeper, up to the keeper's end.
	auto Kept = [&Kind, &Lines, &EndPoint](int32 I, int32& Lo, int32& Hi)
	{
		const FLine& Line = Lines[I];
		Lo = 0;
		Hi = Line.Pts.Num() - 1;
		for (int32 Side = 0; Side < 2; ++Side)
		{
			const FLink& Link = Kind.Links[2 * I + Side];
			if (Link.Other == INDEX_NONE || !Link.bOverlap || Link.bKeeps) continue;
			double Distance = 0.0, Arc = 0.0;
			ClosestOnPolyline(Line.Pts, Line.Cum, EndPoint(Link.Other), Unlimited, Distance, Arc);
			if (Side == 0)
				while (Lo <= Hi && Line.Cum[Lo] <= Arc) ++Lo;
			else
				while (Hi >= Lo && Line.Cum[Hi] >= Arc) --Hi;
		}
		return Lo <= Hi;
	};
	for (int32 I = 0; I < Count; ++I)
	{
		int32 Lo = 0, Hi = 0;
		if (!Lines[I].bAlive || Kept(I, Lo, Hi)) continue;
		// Trimmed at both ends with no vertex left between: let this fragment keep one overlap instead.
		bool bFixed = false;
		for (int32 Side = 0; Side < 2 && !bFixed; ++Side)
		{
			FLink& Mine = Kind.Links[2 * I + Side];
			if (Mine.Other == INDEX_NONE || !Mine.bOverlap || Mine.bKeeps) continue;
			FLink& Theirs = Kind.Links[Mine.Other];
			Mine.bKeeps = true;
			Theirs.bKeeps = false;
			bFixed = Kept(I, Lo, Hi) && Kept(Mine.Other / 2, Lo, Hi);
			if (!bFixed)
			{
				Mine.bKeeps = false;
				Theirs.bKeeps = true;
			}
		}
		if (bFixed) continue;
		for (int32 Side = 0; Side < 2; ++Side)
		{
			const int32 E = 2 * I + Side;
			const int32 Other = Kind.Links[E].Other;
			if (Other == INDEX_NONE || !Kind.Links[E].bOverlap) continue;
			Kind.Clusters[ClusterOf[E]].Ambiguous.Add(TEXT("an overlap left one fragment without a vertex of its own: not joined"));
			Kind.Links[E] = FLink();
			Kind.Links[Other] = FLink();
		}
	}
	for (int32 I = 0; I < Count; ++I)
		if (Lines[I].bAlive) Kept(I, Lines[I].Lo, Lines[I].Hi);

	// --- Chains of linked fragments.
	{
		TArray<bool> Visited;
		Visited.Init(false, Count);
		for (int32 X = 0; X < Count; ++X)
		{
			if (!Lines[X].bAlive || Visited[X]) continue;
			// Walk back from the start of X to the chain's first fragment (or around a ring back to X).
			int32 Current = X, Entry = 0;
			bool bClosed = false;
			for (;;)
			{
				const int32 Other = Kind.Links[2 * Current + Entry].Other;
				if (Other == INDEX_NONE) break;
				if (Other / 2 == X)
				{
					bClosed = true;
					break;
				}
				Current = Other / 2;
				Entry = 1 - (Other & 1);
			}
			if (bClosed)
			{
				Current = X;
				Entry = 0;
			}
			FPath Path;
			Path.bClosed = bClosed;
			const int32 Start = Current;
			for (;;)
			{
				Path.Chain.Add(TPair<int32, bool>(Current, Entry == 1));
				Visited[Current] = true;
				const int32 Other = Kind.Links[2 * Current + (1 - Entry)].Other;
				if (Other == INDEX_NONE || Other / 2 == Start) break;
				Current = Other / 2;
				Entry = Other & 1;
			}
			OrientPath(Kind, Path);
			BuildPathPoints(Kind, Path);
			Kind.Paths.Add(MoveTemp(Path));
		}
	}
	Algo::Sort(Kind.Paths, PathBefore);
	for (int32 P = 0; P < Kind.Paths.Num(); ++P)
	{
		for (int32 S = 0; S < Kind.Paths[P].Segments.Num(); ++S)
		{
			Lines[Kind.Paths[P].Segments[S].Line].Path = P;
			Lines[Kind.Paths[P].Segments[S].Line].Segment = S;
		}
	}

	// --- Nodes: every cluster but a lone free end and a clean join of two.
	int32 NodeCount = 0;
	for (FCluster& Cluster : Kind.Clusters)
	{
		for (const int32 E : Cluster.Members)
		{
			for (const FHit& Hit : Hits[E])
			{
				// A tee needs the same grade: an end under a bridge is not on the bridge.
				if (Lines[Hit.Host].Grade != Lines[E / 2].Grade) continue;
				bool bOverlapPartner = false;
				for (const FOverlap& Overlap : Overlaps)
					bOverlapPartner |= (Overlap.A == E && Overlap.B / 2 == Hit.Host) || (Overlap.B == E && Overlap.A / 2 == Hit.Host);
				if (bOverlapPartner) continue;
				FHit* Known = Cluster.Tees.FindByPredicate([&Hit](const FHit& Tee) { return Tee.Host == Hit.Host; });
				if (!Known) Cluster.Tees.Add(Hit);
				else if (Hit.Distance < Known->Distance) *Known = Hit;
			}
		}
		Algo::Sort(Cluster.Tees, [](const FHit& A, const FHit& B) { return A.Host < B.Host; });

		const TArray<int32>& Members = Cluster.Members;
		const bool bCleanJoin = Members.Num() == 2 && Cluster.KeyCount == 1 && Cluster.Tees.IsEmpty() && Cluster.Ambiguous.IsEmpty() &&
			Kind.Links[Members[0]].Other == Members[1];
		if ((Members.Num() == 1 && Cluster.Tees.IsEmpty()) || bCleanJoin) continue;

		struct FRef
		{
			int32 Path = 0;
			double At = 0.0;
			int32 Which = 0;
			bool bTee = false;
		};
		TArray<FRef> Ends, Through;
		TArray<FString> ThroughGrades;
		for (const int32 E : Members)
		{
			FRef Ref;
			Ref.Path = Lines[E / 2].Path;
			if (const int32 Which = PathEndOf(Kind, E))
			{
				Ref.Which = Which;
				Ends.Add(Ref);
			}
			if (Kind.Links[E].Other == INDEX_NONE) continue;
			ThroughGrades.AddUnique(Lines[E / 2].Grade);
			Ref.At = FMath::Min(EndStation(Kind, E), EndStation(Kind, Kind.Links[E].Other));
			if (!Through.ContainsByPredicate([&Ref](const FRef& Known) { return Known.Path == Ref.Path && FMath::Abs(Known.At - Ref.At) < 1e-6; }))
				Through.Add(Ref);
		}
		for (const FHit& Tee : Cluster.Tees)
		{
			FRef Ref;
			Ref.Path = Lines[Tee.Host].Path;
			Ref.At = StationOf(Kind, Tee.Host, Tee.Arc);
			Ref.bTee = true;
			Through.Add(Ref);
		}
		Algo::Sort(Ends, [](const FRef& A, const FRef& B) { return A.Path != B.Path ? A.Path < B.Path : A.Which < B.Which; });
		Algo::Sort(Through, [](const FRef& A, const FRef& B) { return A.Path != B.Path ? A.Path < B.Path : A.At < B.At; });

		// branch: three or more compatible ends, none joined. tee: an end on the inside of another path.
		// crossing: paths of different grades pass each other here and are not connected. junction: the rest
		// (a side road, a tributary of another class, where a bridge starts).
		const TCHAR* Type = TEXT("junction");
		if (Cluster.bBranch) Type = TEXT("branch");
		else if (Cluster.Tees.Num() && Members.Num() == 1) Type = TEXT("tee");
		else if (Ends.IsEmpty() && Cluster.Tees.IsEmpty() && ThroughGrades.Num() > 1 && ThroughGrades.Num() == Cluster.KeyCount) Type = TEXT("crossing");

		TSharedRef<FJsonObject> Node = MakeShared<FJsonObject>();
		Cluster.Node = Out.Nodes.Num();
		Node->SetNumberField(TEXT("id"), Cluster.Node);
		Node->SetStringField(TEXT("kind"), Kind.Name);
		Node->SetStringField(TEXT("type"), Type);
		Node->SetNumberField(TEXT("x"), EndPoint(Members[0]).X);
		Node->SetNumberField(TEXT("y"), EndPoint(Members[0]).Y);
		Node->SetBoolField(TEXT("connected"), FCString::Strcmp(Type, TEXT("crossing")) != 0);
		FJsonValues EndValues, ThroughValues;
		for (const FRef& Ref : Ends)
		{
			TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
			Json->SetNumberField(TEXT("path"), Kind.Base + Ref.Path);
			Json->SetStringField(TEXT("end"), Ref.Which == 1 ? TEXT("start") : TEXT("end"));
			EndValues.Add(MakeShared<FJsonValueObject>(Json));
		}
		for (const FRef& Ref : Through)
		{
			TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
			Json->SetNumberField(TEXT("path"), Kind.Base + Ref.Path);
			Json->SetNumberField(TEXT("at_cm"), Ref.At);
			if (Ref.bTee) Json->SetBoolField(TEXT("tee"), true);
			ThroughValues.Add(MakeShared<FJsonValueObject>(Json));
		}
		Node->SetArrayField(TEXT("ends"), EndValues);
		Node->SetArrayField(TEXT("through"), ThroughValues);
		if (Cluster.Ambiguous.Num())
		{
			FJsonValues Notes;
			for (const FString& Note : Cluster.Ambiguous) Notes.Add(MakeShared<FJsonValueString>(Note));
			Node->SetArrayField(TEXT("ambiguous"), Notes);
		}
		Out.Nodes.Add(MakeShared<FJsonValueObject>(Node));
		++NodeCount;
	}

	// --- Gaps: a free path end and the nearest compatible path it was not joined to, within the report radius.
	struct FGap
	{
		int32 FromEnd = 0, FromWhich = 0, ToEnd = INDEX_NONE, ToWhich = 0, ToLine = 0;
		double ToArc = 0.0, Distance = 0.0;
	};
	TArray<FGap> Gaps;
	for (const FCluster& Cluster : Kind.Clusters)
	{
		if (Cluster.Members.Num() != 1 || Cluster.Tees.Num()) continue;
		const int32 E = Cluster.Members[0];
		const int32 Which = PathEndOf(Kind, E);
		if (!Which) continue;
		const FLine& Line = Lines[E / 2];
		const FPath& Own = Kind.Paths[Line.Path];
		const FVector2D& P = EndPoint(E);
		FGap Gap;
		bool bFound = false;
		for (int32 J = 0; J < Count; ++J)
		{
			const FLine& Other = Lines[J];
			double Distance = 0.0, Arc = 0.0, OwnDistance = 0.0, OwnArc = 0.0;
			FVector2D Q;
			if (J == E / 2 || !Other.bAlive || Other.Key != Line.Key || !LineNear(Other, P, GapRadius, &Distance, &Arc, &Q)) continue;
			if (bFound && Distance >= Gap.Distance) continue;
			// Not a gap: the place is where this path already is (its own next fragment, a node it ends at).
			if (ClosestOnPolyline(Own.Pts, Own.Cum, Q, Tol, OwnDistance, OwnArc)) continue;
			bFound = true;
			Gap.Distance = Distance;
			Gap.ToLine = J;
			Gap.ToArc = Arc;
		}
		if (!bFound) continue;
		Gap.FromEnd = E;
		Gap.FromWhich = Which;
		const FLine& To = Lines[Gap.ToLine];
		if (Gap.ToArc <= 0.0 || Gap.ToArc >= To.Length)
		{
			const int32 Other = 2 * Gap.ToLine + (Gap.ToArc <= 0.0 ? 0 : 1);
			if (const int32 OtherWhich = PathEndOf(Kind, Other))
			{
				Gap.ToEnd = Other;
				Gap.ToWhich = OtherWhich;
			}
		}
		// Two free ends that face each other are one gap.
		if (Gaps.ContainsByPredicate([&Gap](const FGap& Known) { return Known.FromEnd == Gap.ToEnd && Known.ToEnd == Gap.FromEnd; })) continue;
		Gaps.Add(Gap);
	}
	Algo::Sort(Gaps, [&Lines](const FGap& A, const FGap& B)
	{
		const int32 PathA = Lines[A.FromEnd / 2].Path, PathB = Lines[B.FromEnd / 2].Path;
		return PathA != PathB ? PathA < PathB : A.FromWhich < B.FromWhich;
	});
	for (const FGap& Gap : Gaps)
	{
		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetStringField(TEXT("kind"), Kind.Name);
		Json->SetObjectField(TEXT("from"), PathEndJson(Kind, Gap.FromEnd, Gap.FromWhich));
		if (Gap.ToEnd != INDEX_NONE)
		{
			Json->SetObjectField(TEXT("to"), PathEndJson(Kind, Gap.ToEnd, Gap.ToWhich));
		}
		else
		{
			TSharedRef<FJsonObject> To = MakeShared<FJsonObject>();
			To->SetNumberField(TEXT("path"), Kind.Base + Lines[Gap.ToLine].Path);
			To->SetNumberField(TEXT("at_cm"), StationOf(Kind, Gap.ToLine, Gap.ToArc));
			Json->SetObjectField(TEXT("to"), To);
		}
		Json->SetNumberField(TEXT("distance_cm"), Gap.Distance);
		Out.Gaps.Add(MakeShared<FJsonValueObject>(Json));
	}

	// --- Paths, duplicates and counts.
	for (int32 P = 0; P < Kind.Paths.Num(); ++P)
	{
		const FPath& Path = Kind.Paths[P];
		const FLine& First = Lines[Path.Segments[0].Line];
		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetNumberField(TEXT("id"), Kind.Base + P);
		Json->SetStringField(TEXT("kind"), Kind.Name);
		Json->SetStringField(TEXT("class"), First.Class);
		Json->SetStringField(TEXT("grade"), First.Grade);
		TArray<FString> Names;
		FJsonValues NameValues, SegmentValues, PointValues, DistanceValues;
		for (const FSegment& Segment : Path.Segments)
		{
			const FLine& Line = Lines[Segment.Line];
			if (!Line.Name.IsEmpty() && !Names.ContainsByPredicate([&Line](const FString& Known) { return Known.Equals(Line.Name, ESearchCase::CaseSensitive); }))
			{
				Names.Add(Line.Name);
				NameValues.Add(MakeShared<FJsonValueString>(Line.Name));
			}
			TSharedRef<FJsonObject> Part = FeatureJson(Kind.Name, Line, false);
			if (!Line.Name.IsEmpty()) Part->SetStringField(TEXT("name"), Line.Name);
			Part->SetBoolField(TEXT("reversed"), Segment.bReversed);
			Part->SetNumberField(TEXT("first_vertex"), Line.Src[Line.Lo]);
			Part->SetNumberField(TEXT("last_vertex"), Line.Src[Line.Hi]);
			Part->SetNumberField(TEXT("source_vertex_count"), Line.SourceCount);
			Part->SetNumberField(TEXT("first_point"), Segment.FirstPoint);
			Part->SetNumberField(TEXT("last_point"), Segment.LastPoint);
			Part->SetNumberField(TEXT("start_cm"), Segment.StartCm);
			Part->SetNumberField(TEXT("end_cm"), Segment.EndCm);
			if (Segment.bJoined)
			{
				TSharedRef<FJsonObject> Join = MakeShared<FJsonObject>();
				Join->SetStringField(TEXT("type"), Segment.bOverlap ? TEXT("overlap") : TEXT("end"));
				Join->SetNumberField(TEXT("distance_cm"), Segment.JoinDistance);
				Part->SetObjectField(TEXT("join"), Join);
			}
			SegmentValues.Add(MakeShared<FJsonValueObject>(Part));
		}
		Json->SetArrayField(TEXT("names"), NameValues);
		Json->SetBoolField(TEXT("closed"), Path.bClosed);
		Json->SetStringField(TEXT("orientation"), Path.Orientation);
		Json->SetNumberField(TEXT("length_cm"), Path.Length);
		Json->SetNumberField(TEXT("point_count"), Path.Pts.Num());
		Json->SetArrayField(TEXT("segments"), SegmentValues);
		for (int32 I = 0; I < Path.Pts.Num(); ++I)
		{
			PointValues.Add(MakeShared<FJsonValueObject>(PointJson(Path.Pts[I])));
			DistanceValues.Add(MakeShared<FJsonValueNumber>(Path.Cum[I]));
		}
		Json->SetArrayField(TEXT("ue5_points"), PointValues);
		Json->SetArrayField(TEXT("distance_cm"), DistanceValues);
		Out.Paths.Add(MakeShared<FJsonValueObject>(Json));
	}
	for (const FDuplicate& Duplicate : Duplicates)
	{
		TSharedRef<FJsonObject> Json = FeatureJson(Kind.Name, Lines[Duplicate.Line], true);
		FJsonValues Cover;
		for (const int32 J : Duplicate.Cover) Cover.Add(MakeShared<FJsonValueObject>(FeatureJson(Kind.Name, Lines[J], false)));
		Json->SetArrayField(TEXT("covered_by"), Cover);
		if (Duplicate.Reversed != INDEX_NONE) Json->SetBoolField(TEXT("reversed"), Duplicate.Reversed == 1);
		Out.Duplicates.Add(MakeShared<FJsonValueObject>(Json));
	}
	TSharedRef<FJsonObject> Counts = MakeShared<FJsonObject>();
	Counts->SetNumberField(TEXT("lines"), InputCount);
	Counts->SetNumberField(TEXT("paths"), Kind.Paths.Num());
	Counts->SetNumberField(TEXT("nodes"), NodeCount);
	Counts->SetNumberField(TEXT("gaps"), Gaps.Num());
	Counts->SetNumberField(TEXT("duplicates"), Duplicates.Num());
	Counts->SetNumberField(TEXT("skipped"), SkippedCount);
	Out.Kinds->SetObjectField(Kind.Name, Counts);
}

// --- The path between two anchors ------------------------------------------------------------------------------

struct FSnap
{
	int32 Path = INDEX_NONE;
	double Distance = 0.0, At = 0.0;
	FVector2D Point = FVector2D::ZeroVector;
};

static FSnap SnapToKind(const FKind& Kind, const FVector2D& Anchor)
{
	FSnap Best;
	for (int32 P = 0; P < Kind.Paths.Num(); ++P)
	{
		FSnap Snap;
		Snap.Path = P;
		if (ClosestOnPolyline(Kind.Paths[P].Pts, Kind.Paths[P].Cum, Anchor, Unlimited, Snap.Distance, Snap.At, &Snap.Point) &&
			(Best.Path == INDEX_NONE || Snap.Distance < Best.Distance))
			Best = Snap;
	}
	return Best;
}

// Shortest way along the joined paths. Paths connect where their ends meet (a node) and where an end lies on
// another path (a tee); two paths of different grades that only pass each other do not.
static TSharedRef<FJsonObject> RouteJson(const TArray<FKind>& Kinds, const FVector2D& AnchorA, const FVector2D& AnchorB)
{
	TSharedRef<FJsonObject> Route = MakeShared<FJsonObject>();
	const FKind* Chosen = nullptr;
	FSnap Snaps[2];
	for (const FKind& Kind : Kinds)
	{
		const FSnap A = SnapToKind(Kind, AnchorA), B = SnapToKind(Kind, AnchorB);
		if (A.Path == INDEX_NONE) continue;
		if (!Chosen || FMath::Max(A.Distance, B.Distance) < FMath::Max(Snaps[0].Distance, Snaps[1].Distance))
		{
			Chosen = &Kind;
			Snaps[0] = A;
			Snaps[1] = B;
		}
	}
	if (!Chosen)
	{
		Route->SetBoolField(TEXT("found"), false);
		Route->SetStringField(TEXT("reason"), TEXT("there are no paths"));
		return Route;
	}
	const FKind& Kind = *Chosen;
	Route->SetStringField(TEXT("kind"), Kind.Name);
	FJsonValues AnchorValues;
	const FVector2D Anchors[2] = {AnchorA, AnchorB};
	for (int32 I = 0; I < 2; ++I)
	{
		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetNumberField(TEXT("x"), Anchors[I].X);
		Json->SetNumberField(TEXT("y"), Anchors[I].Y);
		Json->SetNumberField(TEXT("path"), Kind.Base + Snaps[I].Path);
		Json->SetNumberField(TEXT("at_cm"), Snaps[I].At);
		Json->SetNumberField(TEXT("snap_distance_cm"), Snaps[I].Distance);
		Json->SetObjectField(TEXT("snapped"), PointJson(Snaps[I].Point));
		AnchorValues.Add(MakeShared<FJsonValueObject>(Json));
	}
	Route->SetArrayField(TEXT("anchors"), AnchorValues);

	// Graph vertices: one per cluster and grade, plus the two anchors.
	TMap<FString, int32> VertexIds;
	TArray<int32> VertexNode;
	auto Vertex = [&VertexIds, &VertexNode](const FString& Name, int32 Node)
	{
		if (const int32* Known = VertexIds.Find(Name)) return *Known;
		VertexNode.Add(Node);
		return VertexIds.Add(Name, VertexNode.Num() - 1);
	};
	TArray<TArray<TPair<double, int32>>> Stations;
	Stations.SetNum(Kind.Paths.Num());
	TArray<TPair<int32, int32>> Free;   // pairs of vertices joined at no cost
	for (int32 C = 0; C < Kind.Clusters.Num(); ++C)
	{
		const FCluster& Cluster = Kind.Clusters[C];
		TArray<FString> Grades;
		TArray<bool> bTerminates;
		for (const int32 E : Cluster.Members)
		{
			const FLine& Line = Kind.Lines[E / 2];
			const int32 V = Vertex(FString::Printf(TEXT("%d|%s"), C, *Line.Grade), Cluster.Node);
			// Two ends joined inside a path are one place on it: one station (the earlier end's), so that the step
			// from one fragment to the next is walked like any other. Where a ring closes, both ends keep theirs.
			const int32 Joined = Kind.Links[E].Other;
			const double Station = EndStation(Kind, E);
			const bool bSecondOfJoint = Joined != INDEX_NONE && Joined < E &&
				!(Kind.Paths[Line.Path].bClosed && FMath::Abs(Station - EndStation(Kind, Joined)) >= Kind.Paths[Line.Path].Length);
			if (!bSecondOfJoint) Stations[Line.Path].Add(TPair<double, int32>(Station, V));
			int32 Slot = Grades.IndexOfByPredicate([&Line](const FString& Grade) { return Grade.Equals(Line.Grade, ESearchCase::CaseSensitive); });
			if (Slot == INDEX_NONE)
			{
				Slot = Grades.Add(Line.Grade);
				bTerminates.Add(false);
			}
			if (Kind.Links[E].Other == INDEX_NONE) bTerminates[Slot] = true;
		}
		for (const FHit& Tee : Cluster.Tees)
		{
			const FLine& Host = Kind.Lines[Tee.Host];
			const int32 V = Vertex(FString::Printf(TEXT("%d|%s"), C, *Host.Grade), Cluster.Node);
			Stations[Host.Path].Add(TPair<double, int32>(StationOf(Kind, Tee.Host, Tee.Arc), V));
		}
		// Ends of different grades connect only where one of them stops (a bridge meets its approach road).
		for (int32 A = 0; A < Grades.Num(); ++A)
			for (int32 B = A + 1; B < Grades.Num(); ++B)
				if (bTerminates[A] || bTerminates[B])
					Free.Add(TPair<int32, int32>(Vertex(FString::Printf(TEXT("%d|%s"), C, *Grades[A]), Cluster.Node),
						Vertex(FString::Printf(TEXT("%d|%s"), C, *Grades[B]), Cluster.Node)));
	}
	const int32 Source = Vertex(TEXT("anchor a"), INDEX_NONE);
	const int32 Target = Vertex(TEXT("anchor b"), INDEX_NONE);
	Stations[Snaps[0].Path].Add(TPair<double, int32>(Snaps[0].At, Source));
	Stations[Snaps[1].Path].Add(TPair<double, int32>(Snaps[1].At, Target));

	struct FEdge
	{
		int32 To = 0, Path = INDEX_NONE;
		double Cost = 0.0, From = 0.0, Until = 0.0;
	};
	TArray<TArray<FEdge>> Edges;
	Edges.SetNum(VertexNode.Num());
	for (int32 P = 0; P < Stations.Num(); ++P)
	{
		TArray<TPair<double, int32>>& List = Stations[P];
		Algo::Sort(List, [](const TPair<double, int32>& A, const TPair<double, int32>& B) { return A.Key != B.Key ? A.Key < B.Key : A.Value < B.Value; });
		for (int32 I = 0; I + 1 < List.Num(); ++I)
		{
			if (List[I].Value == List[I + 1].Value) continue;
			FEdge Edge;
			Edge.Path = P;
			Edge.Cost = List[I + 1].Key - List[I].Key;
			Edge.To = List[I + 1].Value;
			Edge.From = List[I].Key;
			Edge.Until = List[I + 1].Key;
			Edges[List[I].Value].Add(Edge);
			Edge.To = List[I].Value;
			Edge.From = List[I + 1].Key;
			Edge.Until = List[I].Key;
			Edges[List[I + 1].Value].Add(Edge);
		}
	}
	for (const TPair<int32, int32>& Pair : Free)
	{
		FEdge Edge;
		Edge.To = Pair.Value;
		Edges[Pair.Key].Add(Edge);
		Edge.To = Pair.Key;
		Edges[Pair.Value].Add(Edge);
	}

	TArray<double> Best;
	Best.Init(Unlimited, VertexNode.Num());
	TArray<int32> PreviousVertex, PreviousEdge;
	PreviousVertex.Init(INDEX_NONE, VertexNode.Num());
	PreviousEdge.Init(INDEX_NONE, VertexNode.Num());
	using FQueued = TPair<double, int32>;
	const auto Sooner = [](const FQueued& A, const FQueued& B) { return A.Key != B.Key ? A.Key < B.Key : A.Value < B.Value; };
	TArray<FQueued> Queue;
	Best[Source] = 0.0;
	Queue.HeapPush(FQueued(0.0, Source), Sooner);
	while (Queue.Num())
	{
		FQueued Next;
		Queue.HeapPop(Next, Sooner, EAllowShrinking::No);
		const int32 V = Next.Value;
		if (Next.Key > Best[V]) continue;
		if (V == Target) break;
		for (int32 I = 0; I < Edges[V].Num(); ++I)
		{
			const FEdge& Edge = Edges[V][I];
			const double Cost = Next.Key + Edge.Cost;
			if (Cost >= Best[Edge.To]) continue;
			Best[Edge.To] = Cost;
			PreviousVertex[Edge.To] = V;
			PreviousEdge[Edge.To] = I;
			Queue.HeapPush(FQueued(Cost, Edge.To), Sooner);
		}
	}
	if (Best[Target] == Unlimited)
	{
		Route->SetBoolField(TEXT("found"), false);
		Route->SetStringField(TEXT("reason"), TEXT("the two anchors snap to paths that are not connected (see nodes and gaps)"));
		return Route;
	}

	TArray<FEdge> Steps;
	TArray<int32> Passed;
	for (int32 V = Target; V != Source; V = PreviousVertex[V])
	{
		Steps.Insert(Edges[PreviousVertex[V]][PreviousEdge[V]], 0);
		if (VertexNode[V] != INDEX_NONE && !Passed.Contains(VertexNode[V])) Passed.Insert(VertexNode[V], 0);
	}
	struct FLeg
	{
		int32 Path = 0;
		double From = 0.0, Until = 0.0;
	};
	TArray<FLeg> Legs;
	for (const FEdge& Step : Steps)
	{
		if (Step.Path == INDEX_NONE || Step.From == Step.Until) continue;
		if (Legs.Num() && Legs.Last().Path == Step.Path && Legs.Last().Until == Step.From &&
			(Legs.Last().Until < Legs.Last().From) == (Step.Until < Step.From))
		{
			Legs.Last().Until = Step.Until;
			continue;
		}
		FLeg Leg;
		Leg.Path = Step.Path;
		Leg.From = Step.From;
		Leg.Until = Step.Until;
		Legs.Add(Leg);
	}

	// Route points: the snapped anchors and, between them, the vertices of the paths walked.
	TArray<FVector2D> Points;
	Points.Add(Snaps[0].Point);
	FJsonValues LegValues;
	for (int32 L = 0; L < Legs.Num(); ++L)
	{
		const FLeg& Leg = Legs[L];
		const FPath& Path = Kind.Paths[Leg.Path];
		const bool bReversed = Leg.Until < Leg.From;
		const double Lo = FMath::Min(Leg.From, Leg.Until), Hi = FMath::Max(Leg.From, Leg.Until);
		for (int32 N = 0; N < Path.Pts.Num(); ++N)
		{
			const int32 I = bReversed ? Path.Pts.Num() - 1 - N : N;
			const double At = Path.Cum[I];
			const bool bInside = (At > Lo && At < Hi) || (At == Leg.From && L > 0) || (At == Leg.Until && L + 1 < Legs.Num());
			if (bInside && Points.Last() != Path.Pts[I]) Points.Add(Path.Pts[I]);
		}
		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetNumberField(TEXT("path"), Kind.Base + Leg.Path);
		Json->SetNumberField(TEXT("from_cm"), Leg.From);
		Json->SetNumberField(TEXT("to_cm"), Leg.Until);
		Json->SetBoolField(TEXT("reversed"), bReversed);
		LegValues.Add(MakeShared<FJsonValueObject>(Json));
	}
	if (Points.Last() != Snaps[1].Point) Points.Add(Snaps[1].Point);
	FJsonValues PointValues, DistanceValues, NodeValues;
	double Length = 0.0;
	for (int32 I = 0; I < Points.Num(); ++I)
	{
		if (I) Length += FVector2D::Distance(Points[I - 1], Points[I]);
		PointValues.Add(MakeShared<FJsonValueObject>(PointJson(Points[I])));
		DistanceValues.Add(MakeShared<FJsonValueNumber>(Length));
	}
	for (const int32 Node : Passed) NodeValues.Add(MakeShared<FJsonValueNumber>(Node));
	Route->SetBoolField(TEXT("found"), true);
	Route->SetNumberField(TEXT("length_cm"), Length);
	Route->SetArrayField(TEXT("legs"), LegValues);
	Route->SetArrayField(TEXT("nodes"), NodeValues);
	Route->SetArrayField(TEXT("ue5_points"), PointValues);
	Route->SetArrayField(TEXT("distance_cm"), DistanceValues);
	return Route;
}

// --- Reading a features document -------------------------------------------------------------------------------

static FString JsonText(const FJsonObject& Object, const TCHAR* Field)
{
	const TSharedPtr<FJsonValue> Value = Object.TryGetField(Field);
	FString Text;
	if (Value.IsValid() && !Value->IsNull() && (Value->Type == EJson::String || Value->Type == EJson::Number)) Value->TryGetString(Text);
	return Text;
}

static FString GradeOf(const FJsonObject& Feature)
{
	const TSharedPtr<FJsonObject>* Tags = nullptr;
	if (!Feature.TryGetObjectField(TEXT("tags"), Tags)) return TEXT("ground");
	auto Set = [Tags](const TCHAR* Field)
	{
		const FString Value = JsonText(**Tags, Field);
		return !Value.IsEmpty() && Value != TEXT("no");
	};
	FString Grade = Set(TEXT("bridge")) ? TEXT("bridge") : (Set(TEXT("tunnel")) ? TEXT("tunnel") : TEXT("ground"));
	const FString Layer = JsonText(**Tags, TEXT("layer"));
	if (!Layer.IsEmpty() && Layer != TEXT("0")) Grade += TEXT("@") + Layer;
	return Grade;
}

static void ReadLines(const FJsonValues& Features, TArray<FLine>& Lines)
{
	for (int32 Index = 0; Index < Features.Num(); ++Index)
	{
		const TSharedPtr<FJsonObject>* Feature = nullptr;
		const FJsonValues* Points = nullptr;
		if (!Features[Index].IsValid() || !Features[Index]->TryGetObject(Feature) || !(*Feature)->TryGetArrayField(TEXT("ue5_points"), Points))
			continue;
		FLine Line;
		Line.Index = Index;
		const FString OsmId = JsonText(**Feature, TEXT("osm_id"));
		if (!OsmId.IsEmpty())
		{
			const FString OsmType = JsonText(**Feature, TEXT("osm_type"));
			Line.Id = (OsmType.IsEmpty() ? TEXT("osm") : OsmType) + TEXT("/") + OsmId;
		}
		else
		{
			Line.Id = JsonText(**Feature, TEXT("id"));
		}
		Line.TileId = JsonText(**Feature, TEXT("tile_id"));
		Line.Name = JsonText(**Feature, TEXT("name"));
		Line.Class = JsonText(**Feature, TEXT("class"));
		Line.Grade = GradeOf(**Feature);
		TArray<FVector2D> Source;
		for (const TSharedPtr<FJsonValue>& Value : *Points)
		{
			const TSharedPtr<FJsonObject>* Point = nullptr;
			double X = 0.0, Y = 0.0;
			if (Value.IsValid() && Value->TryGetObject(Point) && (*Point)->TryGetNumberField(TEXT("x"), X) && (*Point)->TryGetNumberField(TEXT("y"), Y))
				Source.Add(FVector2D(X, Y));
		}
		FinishLine(Line, Source);
		Lines.Add(MoveTemp(Line));
	}
}

// A decimal number, with or without an exponent (an MCP client's 1e-05 included).
static bool ParseNumber(const FString& Text, double& Out)
{
	const FString Clean = Text.TrimStartAndEnd();
	bool bDigit = false;
	for (const TCHAR Character : Clean)
	{
		bDigit |= FChar::IsDigit(Character);
		if (!FChar::IsDigit(Character) && Character != TEXT('+') && Character != TEXT('-') && Character != TEXT('.') &&
			Character != TEXT('e') && Character != TEXT('E'))
			return false;
	}
	Out = FCString::Atod(*Clean);
	return bDigit && FMath::IsFinite(Out);
}

// "x,y" or [x, y] (a third value, z, is ignored).
static bool ParseAnchor(const FString& Text, FVector2D& Out)
{
	TArray<FString> Parts;
	Text.Replace(TEXT("["), TEXT("")).Replace(TEXT("]"), TEXT("")).Replace(TEXT("\""), TEXT("")).ParseIntoArray(Parts, TEXT(","), true);
	return (Parts.Num() == 2 || Parts.Num() == 3) && ParseNumber(Parts[0], Out.X) && ParseNumber(Parts[1], Out.Y);
}

struct FOptions
{
	double Tolerance = DefaultToleranceCm;
	bool bRoute = false;
	FVector2D AnchorA = FVector2D::ZeroVector, AnchorB = FVector2D::ZeroVector;
	FString Failure;
};

static FOptions ReadOptions(const FParams& Params)
{
	FOptions Options;
	const FString Tolerance = Param(Params, TEXT("join_tolerance_cm")).TrimStartAndEnd();
	if (!Tolerance.IsEmpty())
	{
		if (!ParseNumber(Tolerance, Options.Tolerance) || Options.Tolerance < 0.0 || Options.Tolerance > 100000.0)
			Options.Failure = TEXT("join_tolerance_cm must be a number of centimetres from 0 to 100000.");
	}
	const FString A = Param(Params, TEXT("anchor_a")).TrimStartAndEnd(), B = Param(Params, TEXT("anchor_b")).TrimStartAndEnd();
	if (A.IsEmpty() != B.IsEmpty())
		Options.Failure = TEXT("anchor_a and anchor_b go together: pass both or neither.");
	else if (!A.IsEmpty())
	{
		Options.bRoute = true;
		if (!ParseAnchor(A, Options.AnchorA) || !ParseAnchor(B, Options.AnchorB))
			Options.Failure = TEXT("anchor_a and anchor_b must each be \"x,y\" or [x, y] in the centimetres of ue5_points.");
	}
	return Options;
}
} // namespace PathJoin

FString JoinParamsError(const FParams& Params)
{
	const PathJoin::FOptions Options = PathJoin::ReadOptions(Params);
	return Options.Failure.IsEmpty() ? FString() : Error(TEXT("INVALID_PARAMS"), Options.Failure);
}

FString JoinedPathsFile(const FString& FeaturesFile)
{
	return FPaths::GetBaseFilename(FeaturesFile, false) + TEXT("_joined.json");
}

FBody JoinFeatures(const FString& FeaturesJson, const FString& FeaturesFile, const FString& JoinedFile, const FParams& Params)
{
	using namespace PathJoin;
	auto Fail = [](const TCHAR* Code, const FString& Message)
	{
		FBody Failure = MakeShared<FJsonObject>();
		Failure->SetBoolField(TEXT("success"), false);
		Failure->SetStringField(TEXT("error"), Code);
		Failure->SetStringField(TEXT("message"), Message);
		return Failure;
	};
	const FOptions Options = ReadOptions(Params);
	if (!Options.Failure.IsEmpty()) return Fail(TEXT("INVALID_PARAMS"), Options.Failure);

	TSharedPtr<FJsonObject> Document;
	// Numbers stay text, so a 64-bit osm_id is read exactly.
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(FeaturesJson), Document, FJsonSerializer::EFlags::StoreNumbersAsStrings) || !Document.IsValid())
		return Fail(TEXT("PARSE_ERROR"), TEXT("The features file is not JSON."));

	// One set of lines per kind: "waterways" of a water file, each category of a map features file.
	TArray<FKind> Kinds;
	TArray<TArray<FLine>> Inputs;
	auto AddKind = [&Kinds, &Inputs, &Options](const FString& Name, const FJsonValues& Features)
	{
		TArray<FLine> Lines;
		ReadLines(Features, Lines);
		if (Lines.IsEmpty()) return;
		Kinds.AddDefaulted_GetRef().Name = Name;
		Kinds.Last().Tolerance = Options.Tolerance;
		Inputs.Add(MoveTemp(Lines));
	};
	const FJsonValues* Waterways = nullptr;
	if (Document->TryGetArrayField(TEXT("waterways"), Waterways)) AddKind(TEXT("waterways"), *Waterways);
	const TSharedPtr<FJsonObject>* Categories = nullptr;
	const bool bMapFeatures = Document->TryGetObjectField(TEXT("features"), Categories);
	if (bMapFeatures)
	{
		TArray<FString> Names;
		for (const auto& Category : (*Categories)->Values) Names.Add(FString(*Category.Key));
		Algo::Sort(Names, [](const FString& A, const FString& B) { return A.Compare(B, ESearchCase::CaseSensitive) < 0; });
		for (const FString& Name : Names)
		{
			const FJsonValues* Features = nullptr;
			if ((*Categories)->TryGetArrayField(Name, Features)) AddKind(Name, *Features);
		}
	}
	if (!Waterways && !bMapFeatures)
		return Fail(TEXT("INVALID_FILE"), TEXT("Expected a file written by get_water_features (waterways) or get_map_features (features)."));
	if (Kinds.IsEmpty())
		return Fail(TEXT("NO_LINES"), TEXT("The file has no line features with ue5_points (lines are waterways, roads, tracks_paths, railways, barriers and water lines)."));

	FOutput Out;
	for (int32 K = 0; K < Kinds.Num(); ++K)
	{
		Kinds[K].Base = Out.Paths.Num();
		JoinKind(Kinds[K], Inputs[K], Out);
	}

	FBody Joined = MakeShared<FJsonObject>();
	Joined->SetStringField(TEXT("format"), TEXT("vibeue-joined-paths-1"));
	Joined->SetStringField(TEXT("source_file"), FeaturesFile);
	for (const TCHAR* Field : {TEXT("source"), TEXT("alignment"), TEXT("center"), TEXT("map_size_km"), TEXT("attribution"), TEXT("license")})
		if (const TSharedPtr<FJsonValue> Value = Document->TryGetField(Field)) Joined->SetField(Field, Value);
	Joined->SetStringField(TEXT("units"), TEXT("cm"));
	Joined->SetStringField(TEXT("origin"), TEXT("The map centre (center) is x 0, y 0, as in the source file's ue5_points. Add the landscape actor's location if it is not at the world origin."));
	// A map features file is always on the landscape's axes; a water file says which axes it was written with.
	FString Axes = TEXT("+X east, +Y south (north is negative Y)"), Note;
	if (!bMapFeatures && Document->TryGetStringField(TEXT("ue5_coordinate_note"), Note)) Axes = Note;
	Joined->SetStringField(TEXT("axes"), Axes);
	Joined->SetNumberField(TEXT("tolerance_cm"), Options.Tolerance);
	Joined->SetNumberField(TEXT("gap_report_cm"), FMath::Max(10.0 * Options.Tolerance, 1000.0));
	FJsonValues Rules;
	for (const TCHAR* Rule : {
		TEXT("A path joins fragments of one kind, class and grade (ground, bridge, tunnel; from the bridge, tunnel and layer tags). Its ue5_points are source vertices in path order, with distance_cm the distance along the path at each point."),
		TEXT("Two fragments join where exactly two compatible ends meet within tolerance_cm, or run along each other (a tile overlap: the overlapping vertices of one fragment are left out). Nothing is added across a gap: see gaps."),
		TEXT("Each segment names its source: feature_index is the position in the source file's array of that kind, first_vertex..last_vertex the vertices used (in source order; walked backwards when reversed is true)."),
		TEXT("orientation: a path runs the way most of its fragments were drawn, by length (source: all of them; majority: some were reversed). On a tie an open path starts at its western end (west_to_east) and a closed one with its first fragment."),
		TEXT("nodes: branch = three or more compatible ends meet, none joined. tee = an end lies on another path. junction = ends of different class or grade meet. crossing = paths of different grades pass, not connected. ambiguous lists what could not be decided."),
		TEXT("duplicates are fragments that lie on other fragments along their whole length (a copy from the neighbouring tile); skipped are features that are not usable lines."),
		TEXT("The result does not depend on the order of the features in the source file.")})
		Rules.Add(MakeShared<FJsonValueString>(Rule));
	Joined->SetArrayField(TEXT("rules"), Rules);
	Joined->SetObjectField(TEXT("kinds"), Out.Kinds);
	Joined->SetArrayField(TEXT("paths"), Out.Paths);
	Joined->SetArrayField(TEXT("nodes"), Out.Nodes);
	Joined->SetArrayField(TEXT("gaps"), Out.Gaps);
	Joined->SetArrayField(TEXT("duplicates"), Out.Duplicates);
	Joined->SetArrayField(TEXT("skipped"), Out.Skipped);
	TSharedPtr<FJsonObject> Route;
	if (Options.bRoute)
	{
		Route = RouteJson(Kinds, Options.AnchorA, Options.AnchorB);
		Joined->SetObjectField(TEXT("route"), Route);
	}
	if (!SaveText(Serialize(Joined), JoinedFile))
		return Fail(TEXT("SAVE_ERROR"), FString::Printf(TEXT("Could not write %s."), *JoinedFile));

	// The reply: counts and the longest paths. The geometry is in the file.
	FBody Reply = MakeShared<FJsonObject>();
	Reply->SetBoolField(TEXT("success"), true);
	Reply->SetStringField(TEXT("file"), JoinedFile);
	Reply->SetStringField(TEXT("source_file"), FeaturesFile);
	Reply->SetNumberField(TEXT("tolerance_cm"), Options.Tolerance);
	Reply->SetStringField(TEXT("units"), TEXT("cm"));
	Reply->SetObjectField(TEXT("kinds"), Out.Kinds);
	Reply->SetNumberField(TEXT("path_count"), Out.Paths.Num());
	Reply->SetNumberField(TEXT("node_count"), Out.Nodes.Num());
	Reply->SetNumberField(TEXT("gap_count"), Out.Gaps.Num());
	Reply->SetNumberField(TEXT("duplicate_count"), Out.Duplicates.Num());
	Reply->SetNumberField(TEXT("skipped_count"), Out.Skipped.Num());
	TArray<TSharedPtr<FJsonObject>> Ranked;
	for (const TSharedPtr<FJsonValue>& Value : Out.Paths) Ranked.Add(Value->AsObject());
	Algo::Sort(Ranked, [](const TSharedPtr<FJsonObject>& A, const TSharedPtr<FJsonObject>& B)
	{
		const double LengthA = A->GetNumberField(TEXT("length_cm")), LengthB = B->GetNumberField(TEXT("length_cm"));
		return LengthA != LengthB ? LengthA > LengthB : A->GetIntegerField(TEXT("id")) < B->GetIntegerField(TEXT("id"));
	});
	FJsonValues Longest;
	for (int32 I = 0; I < Ranked.Num() && I < 10; ++I)
	{
		FBody Row = MakeShared<FJsonObject>();
		for (const TCHAR* Field : {TEXT("id"), TEXT("kind"), TEXT("class"), TEXT("grade"), TEXT("names"), TEXT("closed"), TEXT("length_cm"), TEXT("point_count")})
			Row->SetField(Field, Ranked[I]->TryGetField(Field));
		Row->SetNumberField(TEXT("segment_count"), Ranked[I]->GetArrayField(TEXT("segments")).Num());
		Longest.Add(MakeShared<FJsonValueObject>(Row));
	}
	Reply->SetArrayField(TEXT("longest_paths"), Longest);
	if (Route.IsValid())
	{
		FBody Row = MakeShared<FJsonObject>();
		for (const TCHAR* Field : {TEXT("found"), TEXT("reason"), TEXT("kind"), TEXT("length_cm"), TEXT("anchors"), TEXT("legs"), TEXT("nodes")})
			if (const TSharedPtr<FJsonValue> Value = Route->TryGetField(Field)) Row->SetField(Field, Value);
		Reply->SetObjectField(TEXT("route"), Row);
	}
	Reply->SetStringField(TEXT("message"), FString::Printf(
		TEXT("Joined paths saved to %s: paths[] (ue5_points, distance_cm, segments with their source feature), nodes[], gaps[], duplicates[]%s. Centimetres, same origin and axes as the source file's ue5_points."),
		*JoinedFile, Route.IsValid() ? TEXT(", route") : TEXT("")));
	return Reply;
}

FString JoinPathsAction(const FParams& Params)
{
	const FString File = Param(Params, TEXT("file")).TrimStartAndEnd();
	if (File.IsEmpty())
		return Error(TEXT("MISSING_PARAMS"), TEXT("file is required: the path of a JSON file written by get_water_features or get_map_features."));
	FString Text;
	if (!FFileHelper::LoadFileToString(Text, *File))
		return Error(TEXT("FILE_NOT_FOUND"), FString::Printf(TEXT("Could not read %s."), *File));
	const FString SaveTo = Param(Params, TEXT("save_path")).TrimStartAndEnd();
	return Serialize(JoinFeatures(Text, File, SaveTo.IsEmpty() ? JoinedPathsFile(File) : SaveTo, Params));
}
} // namespace VibeUE::Terrain
