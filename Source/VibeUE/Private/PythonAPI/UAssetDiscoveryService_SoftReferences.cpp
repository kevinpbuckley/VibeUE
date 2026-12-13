// Copyright Buckley Builds LLC 2026 All Rights Reserved.
//
// AssetDiscoveryService.ListSoftReferences / ReplaceSoftReferences (#763): read and retarget the soft references an
// asset holds as PATHS. Nothing here resolves a reference: no FSoftObjectPtr::Get / LoadSynchronous, no
// FSoftObjectPath::ResolveObject / TryLoad on a stored value, no property export that would load. The target columns
// come from the asset registry and from FindObject (which only looks at what is already in memory). The one load is
// the OWNING asset, and a map is refused before that load.

#include "PythonAPI/UAssetDiscoveryService.h"
#include "Utils/VibeUEPIEGuard.h"
#include "Utils/VibeUEToolError.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "DataTableEditorUtils.h"
#include "Engine/Blueprint.h"
#include "Engine/DataTable.h"
#include "Engine/World.h"
#include "Misc/PackageName.h"
#include "ScopedTransaction.h"
#include "StructUtils/InstancedStruct.h"
#include "UObject/Package.h"
#include "UObject/PropertyAccessUtil.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/SoftObjectPtr.h"
#include "UObject/UnrealType.h"

namespace VibeUESoftReferences
{
	const int32 MaxListedFields = 500;      // Fields returned by one ListSoftReferences call
	const int32 MaxWalkedFields = 50000;    // Soft reference fields one walk collects
	const int32 MaxWalkedObjects = 4096;    // Sub-objects one walk descends into
	const int32 MaxWalkDepth = 32;
	const int32 MaxNamedInMessage = 12;     // Property paths quoted in one error message

	/** One step of a property path: a property name and, for a container element, its subscript. */
	struct FPathSegment
	{
		FString Name;           // Authored name (a user struct's "Map", not "Map_3_A1B2...")
		FString RawName;        // FProperty name, accepted as well
		FString Subscript;      // "2" or a map key's text, without quotes
		bool bHasSubscript = false;
		bool bQuoteSubscript = false;
	};

	/** A soft reference field found by the walk: where it is, and the memory that holds its path. */
	struct FFoundField
	{
		TArray<FPathSegment> Segments;
		FProperty* Leaf = nullptr;              // FSoftObjectProperty, or an FStructProperty of FSoftObjectPath / FSoftClassPath
		const FProperty* MetaSource = nullptr;  // The named property that carries AllowedClasses / MetaClass metadata
		void* ValuePtr = nullptr;
		UObject* Owner = nullptr;               // The object to Modify and notify: the asset, or a sub-object it owns
		TArray<FProperty*> Chain;               // Named properties from Owner down to the field
		TMap<FString, int32> ElementIndices;    // Container property name -> element index, for the change event
		FName DataTableRow;
		FString ReadOnlyReason;

		bool IsSoftProperty() const { return Leaf && Leaf->IsA<FSoftObjectProperty>(); }

		FSoftObjectPath Read() const
		{
			return IsSoftProperty()
				? static_cast<const FSoftObjectPtr*>(ValuePtr)->ToSoftObjectPath()
				: *static_cast<const FSoftObjectPath*>(ValuePtr);
		}

		void Write(const FSoftObjectPath& NewPath) const
		{
			if (IsSoftProperty())
			{
				*static_cast<FSoftObjectPtr*>(ValuePtr) = NewPath;   // also drops the cached weak pointer
			}
			else
			{
				*static_cast<FSoftObjectPath*>(ValuePtr) = NewPath;
			}
		}

		FString PathText() const
		{
			FString Text;
			for (const FPathSegment& Segment : Segments)
			{
				if (!Text.IsEmpty())
				{
					Text += TEXT(".");
				}
				Text += Segment.Name;
				if (Segment.bHasSubscript)
				{
					Text += Segment.bQuoteSubscript
						? FString::Printf(TEXT("[\"%s\"]"), *Segment.Subscript)
						: FString::Printf(TEXT("[%s]"), *Segment.Subscript);
				}
			}
			return Text;
		}
	};

	/** Where the walk is: everything a found field copies. */
	struct FWalkCursor
	{
		TArray<FPathSegment> Segments;
		TArray<FProperty*> Chain;
		TMap<FString, int32> ElementIndices;
		UObject* Owner = nullptr;
		FName DataTableRow;
		FString ReadOnlyReason;
		int32 Depth = 0;
	};

	struct FWalkState
	{
		UObject* Root = nullptr;
		TArray<FFoundField> Fields;
		TSet<const UObject*> VisitedObjects;
		bool bTruncated = false;
	};

	bool IsSoftPathStruct(const UScriptStruct* Struct)
	{
		return Struct && Struct->IsChildOf(TBaseStructure<FSoftObjectPath>::Get());
	}

	void WalkStruct(FWalkState& State, const UStruct* Struct, void* Container, const FWalkCursor& Cursor);

	/** Value is one value of Property; the cursor's last segment already names it. */
	void WalkValue(FWalkState& State, FProperty* Property, void* Value, const FWalkCursor& Cursor)
	{
		if (State.bTruncated || !Value)
		{
			return;
		}

		const FStructProperty* StructProperty = CastField<FStructProperty>(Property);
		if (Property->IsA<FSoftObjectProperty>() || (StructProperty && IsSoftPathStruct(StructProperty->Struct)))
		{
			if (State.Fields.Num() >= MaxWalkedFields)
			{
				State.bTruncated = true;
				return;
			}
			FFoundField& Field = State.Fields.AddDefaulted_GetRef();
			Field.Segments = Cursor.Segments;
			Field.Leaf = Property;
			Field.MetaSource = Cursor.Chain.Num() > 0 ? Cursor.Chain.Last() : Property;
			Field.ValuePtr = Value;
			Field.Owner = Cursor.Owner;
			Field.Chain = Cursor.Chain;
			Field.ElementIndices = Cursor.ElementIndices;
			Field.DataTableRow = Cursor.DataTableRow;
			Field.ReadOnlyReason = Cursor.ReadOnlyReason;
			return;
		}

		if (Cursor.Depth >= MaxWalkDepth)
		{
			State.bTruncated = true;
			return;
		}

		if (StructProperty)
		{
			FWalkCursor Child = Cursor;
			++Child.Depth;
			if (StructProperty->Struct == TBaseStructure<FInstancedStruct>::Get())
			{
				FInstancedStruct* Instanced = static_cast<FInstancedStruct*>(Value);
				if (Instanced->IsValid())
				{
					WalkStruct(State, Instanced->GetScriptStruct(), Instanced->GetMutableMemory(), Child);
				}
			}
			else
			{
				WalkStruct(State, StructProperty->Struct, Value, Child);
			}
		}
		else if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(Property))
		{
			FScriptArrayHelper Helper(ArrayProperty, Value);
			for (int32 Index = 0; Index < Helper.Num() && !State.bTruncated; ++Index)
			{
				FWalkCursor Child = Cursor;
				++Child.Depth;
				FPathSegment& Segment = Child.Segments.Last();
				Segment.Subscript = FString::FromInt(Index);
				Segment.bHasSubscript = true;
				Child.ElementIndices.Add(ArrayProperty->GetName(), Index);
				WalkValue(State, ArrayProperty->Inner, Helper.GetRawPtr(Index), Child);
			}
		}
		else if (const FMapProperty* MapProperty = CastField<FMapProperty>(Property))
		{
			FScriptMapHelper Helper(MapProperty, Value);
			for (FScriptMapHelper::FIterator It = Helper.CreateIterator(); It && !State.bTruncated; ++It)
			{
				FString KeyText;
				MapProperty->KeyProp->ExportTextItem_Direct(KeyText, Helper.GetKeyPtr(It), nullptr, nullptr, PPF_None);

				FWalkCursor Child = Cursor;
				++Child.Depth;
				FPathSegment& Segment = Child.Segments.Last();
				Segment.Subscript = KeyText.TrimQuotes();
				Segment.bHasSubscript = true;
				Segment.bQuoteSubscript = true;
				Child.ElementIndices.Add(MapProperty->GetName(), It.GetLogicalIndex());
				WalkValue(State, MapProperty->ValueProp, Helper.GetValuePtr(It), Child);

				// A key is hashed: it is listed, and never written here.
				Child.ReadOnlyReason = TEXT("a map key: changing it would re-key the entry. Write the whole map with ")
					TEXT("EditorToolset.ObjectToolset.SetProperties.");
				WalkValue(State, MapProperty->KeyProp, Helper.GetKeyPtr(It), Child);
			}
		}
		else if (const FSetProperty* SetProperty = CastField<FSetProperty>(Property))
		{
			FScriptSetHelper Helper(SetProperty, Value);
			for (FScriptSetHelper::FIterator It = Helper.CreateIterator(); It && !State.bTruncated; ++It)
			{
				FWalkCursor Child = Cursor;
				++Child.Depth;
				FPathSegment& Segment = Child.Segments.Last();
				Segment.Subscript = FString::FromInt(It.GetLogicalIndex());
				Segment.bHasSubscript = true;
				Child.ReadOnlyReason = TEXT("a set element: changing it would re-hash the set. Write the whole set with ")
					TEXT("EditorToolset.ObjectToolset.SetProperties.");
				WalkValue(State, SetProperty->ElementProp, Helper.GetElementPtr(It), Child);
			}
		}
		else if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(Property))
		{
			// A sub-object the asset owns (an instanced object, a graph node): its properties are part of the asset.
			// Anything else a hard reference points at is another asset, or a class, and is left alone. A pointer that
			// is not resolved yet is an import from another package: reading it through would load that package.
			const TObjectPtr<UObject> SubObjectPtr = ObjectProperty->GetObjectPtrPropertyValue(Value);
			if (!SubObjectPtr.IsResolved())
			{
				return;
			}
			UObject* SubObject = SubObjectPtr.Get();
			if (!SubObject || SubObject == State.Root || !SubObject->IsIn(State.Root) || State.VisitedObjects.Contains(SubObject))
			{
				return;
			}
			if (State.VisitedObjects.Num() >= MaxWalkedObjects)
			{
				State.bTruncated = true;
				return;
			}
			State.VisitedObjects.Add(SubObject);

			FWalkCursor Child = Cursor;
			++Child.Depth;
			Child.Owner = SubObject;
			Child.Chain.Reset();
			Child.ElementIndices.Reset();
			WalkStruct(State, SubObject->GetClass(), SubObject, Child);
		}
	}

	void WalkStruct(FWalkState& State, const UStruct* Struct, void* Container, const FWalkCursor& Cursor)
	{
		if (!Struct || !Container)
		{
			return;
		}
		for (TFieldIterator<FProperty> It(Struct); It && !State.bTruncated; ++It)
		{
			FProperty* Property = *It;
			// Not saved with the asset, so not a reference the asset holds.
			if (Property->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient | CPF_Deprecated)
				|| Property->HasMetaData(TEXT("DeprecatedProperty")))
			{
				continue;
			}
			for (int32 Index = 0; Index < Property->ArrayDim; ++Index)
			{
				FWalkCursor Child = Cursor;
				FPathSegment& Segment = Child.Segments.AddDefaulted_GetRef();
				Segment.Name = Property->GetAuthoredName();
				Segment.RawName = Property->GetName();
				if (Property->ArrayDim > 1)
				{
					Segment.Subscript = FString::FromInt(Index);
					Segment.bHasSubscript = true;
					Child.ElementIndices.Add(Property->GetName(), Index);
				}
				Child.Chain.Add(Property);
				WalkValue(State, Property, Property->ContainerPtrToValuePtr<void>(Container, Index), Child);
			}
		}
	}

	/** "Levels[2].Map" -> segments. Empty subscripts ("Levels[].Map") mean every element. False on unbalanced brackets. */
	bool ParsePath(const FString& Text, TArray<FPathSegment>& OutSegments)
	{
		OutSegments.Reset();
		const FString Path = Text.TrimStartAndEnd();
		int32 Index = 0;
		while (Index < Path.Len())
		{
			FPathSegment Segment;
			while (Index < Path.Len() && Path[Index] != TEXT('.') && Path[Index] != TEXT('['))
			{
				Segment.Name.AppendChar(Path[Index++]);
			}
			Segment.Name.TrimStartAndEndInline();
			Segment.RawName = Segment.Name;
			if (Index < Path.Len() && Path[Index] == TEXT('['))
			{
				++Index;
				FString Subscript;
				TCHAR Quote = 0;
				bool bClosed = false;
				while (Index < Path.Len())
				{
					const TCHAR Ch = Path[Index++];
					if (Quote)
					{
						if (Ch == Quote)
						{
							Quote = 0;
						}
						else
						{
							Subscript.AppendChar(Ch);
						}
					}
					else if (Ch == TEXT('"') || Ch == TEXT('\''))
					{
						Quote = Ch;
					}
					else if (Ch == TEXT(']'))
					{
						bClosed = true;
						break;
					}
					else
					{
						Subscript.AppendChar(Ch);
					}
				}
				if (!bClosed)
				{
					return false;
				}
				Segment.Subscript = Subscript.TrimStartAndEnd();
				Segment.bHasSubscript = !Segment.Subscript.IsEmpty();
			}
			if (Segment.Name.IsEmpty())
			{
				return false;
			}
			OutSegments.Add(MoveTemp(Segment));
			if (Index < Path.Len())
			{
				if (Path[Index] != TEXT('.'))
				{
					return false;
				}
				++Index;
				if (Index >= Path.Len())
				{
					return false;   // trailing dot
				}
			}
		}
		return true;
	}

	/** True when the field is at Pattern, or under it: every pattern segment matches the field's segment at that depth. */
	bool MatchesPattern(const FFoundField& Field, const TArray<FPathSegment>& Pattern)
	{
		if (Pattern.Num() > Field.Segments.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < Pattern.Num(); ++Index)
		{
			const FPathSegment& Want = Pattern[Index];
			const FPathSegment& Have = Field.Segments[Index];
			if (!Want.Name.Equals(Have.Name, ESearchCase::IgnoreCase) && !Want.Name.Equals(Have.RawName, ESearchCase::IgnoreCase))
			{
				return false;
			}
			if (Want.bHasSubscript && (!Have.bHasSubscript || !Want.Subscript.Equals(Have.Subscript, ESearchCase::IgnoreCase)))
			{
				return false;
			}
		}
		return true;
	}

	bool IsNullText(const FString& Text)
	{
		return Text.Equals(TEXT("None"), ESearchCase::IgnoreCase) || Text.Equals(TEXT("null"), ESearchCase::IgnoreCase);
	}

	/**
	 * A caller's path as a full object path: Class'/Game/A.A' -> /Game/A.A, /Game/Maps/L_A -> /Game/Maps/L_A.L_A.
	 * False when it is not a rooted path. "None" is handled by the callers.
	 */
	bool NormalizeObjectPath(const FString& Text, FString& OutObjectPath)
	{
		FString Path = FPackageName::ExportTextPathToObjectPath(Text.TrimStartAndEnd());
		if (!Path.StartsWith(TEXT("/")) || Path.Len() < 2 || Path.Contains(TEXT(" ")))
		{
			return false;
		}
		int32 LastSlash = INDEX_NONE;
		Path.FindLastChar(TEXT('/'), LastSlash);
		if (LastSlash == Path.Len() - 1)
		{
			return false;   // a folder
		}
		if (!Path.Mid(LastSlash + 1).Contains(TEXT(".")))
		{
			Path += TEXT(".") + Path.Mid(LastSlash + 1);
		}
		OutObjectPath = MoveTemp(Path);
		return true;
	}

	/** Field value against a caller's value: full object paths, compared without case; both null also matches. */
	bool HoldsValue(const FSoftObjectPath& Stored, bool bWantNull, const FString& WantObjectPath)
	{
		if (bWantNull)
		{
			return Stored.IsNull();
		}
		return !Stored.IsNull() && Stored.ToString().Equals(WantObjectPath, ESearchCase::IgnoreCase);
	}

	/** What is at a path, from the asset registry and from memory. Never loads. */
	struct FTargetLookup
	{
		bool bFound = false;
		bool bRedirected = false;
		bool bBlueprintGeneratedClass = false;   // Path is /Game/BP.BP_C and Data is the Blueprint asset
		FString RedirectsTo;
		FString ClassPath;
		FAssetData Data;
		UObject* InMemory = nullptr;
	};

	FTargetLookup LookUpTarget(const FSoftObjectPath& Path)
	{
		FTargetLookup Lookup;
		if (Path.IsNull())
		{
			return Lookup;
		}
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		const FSoftObjectPath TopLevel = Path.GetWithoutSubPath();

		Lookup.Data = Registry.GetAssetByObjectPath(TopLevel);
		if (!Lookup.Data.IsValid())
		{
			// The registry lists a Blueprint under /Game/BP.BP, and its generated class /Game/BP.BP_C only while loaded.
			FString AssetName = TopLevel.GetAssetName();
			if (AssetName.RemoveFromEnd(TEXT("_C")) && !AssetName.IsEmpty())
			{
				const FAssetData BlueprintData = Registry.GetAssetByObjectPath(
					FSoftObjectPath(FTopLevelAssetPath(TopLevel.GetLongPackageFName(), FName(*AssetName))));
				if (BlueprintData.IsValid() && !BlueprintData.IsRedirector())
				{
					Lookup.Data = BlueprintData;
					Lookup.bBlueprintGeneratedClass = true;
				}
			}
		}

		if (Lookup.Data.IsValid())
		{
			if (Lookup.Data.IsRedirector())
			{
				Lookup.bRedirected = true;
				Lookup.RedirectsTo = Registry.GetRedirectedObjectPath(TopLevel).ToString();
				Lookup.ClassPath = Lookup.Data.AssetClassPath.ToString();
				return Lookup;
			}
			Lookup.bFound = true;
			Lookup.ClassPath = Lookup.Data.AssetClassPath.ToString();
			return Lookup;
		}

		// Not an asset the registry knows: a native class or another object that is simply in memory.
		Lookup.InMemory = FindObject<UObject>(nullptr, *TopLevel.ToString());
		if (Lookup.InMemory)
		{
			Lookup.bFound = true;
			Lookup.ClassPath = Lookup.InMemory->GetClass()->GetPathName();
			return Lookup;
		}

		// Nothing there. A CoreRedirect may still map the path (the engine applies those when a package loads or saves).
		FSoftObjectPath Redirected = Path;
		if (Redirected.FixupCoreRedirects() && Redirected != Path)
		{
			Lookup.bRedirected = true;
			Lookup.RedirectsTo = Redirected.ToString();
		}
		return Lookup;
	}

	enum class EClassFit : uint8 { Yes, No, Unknown };

	/** Is ClassPath (an asset's class, as the registry has it) Expected or a subclass of it? Without loading a class. */
	EClassFit ClassPathIsA(const FTopLevelAssetPath& ClassPath, const UClass* Expected)
	{
		if (!Expected || Expected == UObject::StaticClass())
		{
			return EClassFit::Yes;
		}
		if (const UClass* Loaded = FindObject<UClass>(nullptr, *ClassPath.ToString()))
		{
			return Loaded->IsChildOf(Expected) ? EClassFit::Yes : EClassFit::No;
		}
		// A Blueprint class that is not loaded: the registry knows its ancestors.
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		TArray<FTopLevelAssetPath> Ancestors;
		if (Registry.GetAncestorClassNames(ClassPath, Ancestors) && Ancestors.Num() > 0)
		{
			return Ancestors.Contains(Expected->GetClassPathName()) ? EClassFit::Yes : EClassFit::No;
		}
		return EClassFit::Unknown;
	}

	UClass* FindClassByNameOrPath(const FString& Text)
	{
		const FString Name = FPackageName::ExportTextPathToObjectPath(Text.TrimStartAndEnd());
		if (Name.IsEmpty())
		{
			return nullptr;
		}
		if (Name.StartsWith(TEXT("/")))
		{
			return FindObject<UClass>(nullptr, *Name);
		}
		if (UClass* Class = FindFirstObject<UClass>(*Name, EFindFirstObjectOptions::NativeFirst))
		{
			return Class;
		}
		// "UWorld" / "AActor" as written in C++
		if (Name.Len() > 1 && (Name[0] == TEXT('U') || Name[0] == TEXT('A')) && FChar::IsUpper(Name[1]))
		{
			return FindFirstObject<UClass>(*Name.RightChop(1), EFindFirstObjectOptions::NativeFirst);
		}
		return nullptr;
	}

	/** What the field is declared to hold. bClassReference: the target must be a class deriving from the result. */
	void GetDeclaredClasses(const FFoundField& Field, FString& OutKind, bool& bOutClassReference, TArray<UClass*>& OutClasses, FString& OutText)
	{
		OutClasses.Reset();
		bOutClassReference = false;
		if (const FSoftClassProperty* SoftClass = CastField<FSoftClassProperty>(Field.Leaf))
		{
			OutKind = TEXT("SoftClass");
			bOutClassReference = true;
			if (SoftClass->MetaClass)
			{
				OutClasses.Add(SoftClass->MetaClass);
			}
		}
		else if (const FSoftObjectProperty* SoftObject = CastField<FSoftObjectProperty>(Field.Leaf))
		{
			OutKind = TEXT("SoftObject");
			if (SoftObject->PropertyClass)
			{
				OutClasses.Add(SoftObject->PropertyClass);
			}
		}
		else
		{
			const FStructProperty* StructProperty = CastFieldChecked<FStructProperty>(Field.Leaf);
			bOutClassReference = StructProperty->Struct->IsChildOf(TBaseStructure<FSoftClassPath>::Get());
			OutKind = bOutClassReference ? TEXT("SoftClassPath") : TEXT("SoftObjectPath");
			const FName MetaKey = bOutClassReference ? FName(TEXT("MetaClass")) : FName(TEXT("AllowedClasses"));
			FString MetaText;
			for (const FProperty* Source : { static_cast<const FProperty*>(Field.Leaf), Field.MetaSource })
			{
				if (Source && Source->HasMetaData(MetaKey))
				{
					MetaText = Source->GetMetaData(MetaKey);
					break;
				}
			}
			TArray<FString> Names;
			MetaText.ParseIntoArray(Names, TEXT(","), true);
			for (const FString& Name : Names)
			{
				if (UClass* Class = FindClassByNameOrPath(Name))
				{
					OutClasses.AddUnique(Class);
				}
			}
		}
		TArray<FString> Paths;
		for (const UClass* Class : OutClasses)
		{
			Paths.Add(Class->GetPathName());
		}
		OutText = FString::Join(Paths, TEXT(","));
	}

	FVibeUESoftReferenceField DescribeField(const FFoundField& Field)
	{
		FVibeUESoftReferenceField Out;
		Out.PropertyPath = Field.PathText();
		bool bClassReference = false;
		TArray<UClass*> DeclaredClasses;
		GetDeclaredClasses(Field, Out.Kind, bClassReference, DeclaredClasses, Out.DeclaredClass);
		Out.bWritable = Field.ReadOnlyReason.IsEmpty();
		Out.ReadOnlyReason = Field.ReadOnlyReason;

		const FSoftObjectPath Stored = Field.Read();
		Out.bIsNull = Stored.IsNull();
		if (Out.bIsNull)
		{
			Out.Value = TEXT("None");
			Out.TargetStatus = TEXT("null");
			return Out;
		}
		Out.Value = Stored.ToString();
		Out.PackageName = Stored.GetLongPackageName();
		Out.ObjectName = Stored.GetAssetName();
		Out.SubPath = FString(Stored.GetSubPathUtf8String());

		const FTargetLookup Lookup = LookUpTarget(Stored);
		Out.TargetClass = Lookup.ClassPath;
		if (Lookup.bRedirected)
		{
			Out.TargetStatus = TEXT("redirected");
			Out.RedirectsTo = Lookup.RedirectsTo;
		}
		else
		{
			Out.TargetStatus = Lookup.bFound ? TEXT("found") : TEXT("missing");
		}
		return Out;
	}

	FString NamePaths(const TArray<const FFoundField*>& Fields)
	{
		TArray<FString> Names;
		for (int32 Index = 0; Index < Fields.Num() && Index < MaxNamedInMessage; ++Index)
		{
			Names.Add(Fields[Index]->PathText());
		}
		FString Text = FString::Join(Names, TEXT(", "));
		if (Fields.Num() > MaxNamedInMessage)
		{
			Text += FString::Printf(TEXT(", ... (%d more)"), Fields.Num() - MaxNamedInMessage);
		}
		return Text;
	}

	/** The asset to read, found through the registry first so that a map is refused BEFORE anything is loaded. */
	struct FOwnerAsset
	{
		UObject* Asset = nullptr;       // What AssetPath names
		UObject* WalkRoot = nullptr;    // Whose properties are read: Asset, or a Blueprint's class default object
		UBlueprint* Blueprint = nullptr;
		UDataTable* DataTable = nullptr;
		FString ErrorCode;
		FString ErrorMessage;
	};

	FOwnerAsset ResolveOwnerAsset(const FString& AssetPath)
	{
		FOwnerAsset Owner;
		FString ObjectPath;
		if (!NormalizeObjectPath(AssetPath, ObjectPath))
		{
			Owner.ErrorCode = TEXT("ASSET_NOT_FOUND");
			Owner.ErrorMessage = FString::Printf(
				TEXT("'%s' is not an asset path. Pass a package path (/Game/Data/DA_Campaign) or an object path (/Game/Data/DA_Campaign.DA_Campaign)."),
				*AssetPath);
			return Owner;
		}
		const FSoftObjectPath SoftPath(ObjectPath);
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		const FAssetData Data = Registry.GetAssetByObjectPath(SoftPath);
		const FTopLevelAssetPath WorldClass = UWorld::StaticClass()->GetClassPathName();
		const auto RefuseMap = [&Owner, &ObjectPath]()
		{
			Owner.ErrorCode = TEXT("ASSET_IS_MAP");
			Owner.ErrorMessage = FString::Printf(
				TEXT("'%s' is a map. This call never loads one (a map loaded as an asset stays resident, and the next level change is fatal). ")
				TEXT("Pass the data asset that REFERENCES the map; find it with EditorToolset.AssetToolset.GetReferencers."),
				*ObjectPath);
		};

		if (Data.IsValid())
		{
			if (Data.IsRedirector())
			{
				Owner.ErrorCode = TEXT("ASSET_NOT_FOUND");
				Owner.ErrorMessage = FString::Printf(TEXT("'%s' is an ObjectRedirector to '%s'. Pass that path."),
					*ObjectPath, *Registry.GetRedirectedObjectPath(SoftPath).ToString());
				return Owner;
			}
			if (Data.AssetClassPath == WorldClass || Data.HasAnyPackageFlags(PKG_ContainsMap))
			{
				RefuseMap();
				return Owner;
			}
		}
		else if (!FindObject<UObject>(nullptr, *ObjectPath))
		{
			Owner.ErrorCode = TEXT("ASSET_NOT_FOUND");
			Owner.ErrorMessage = FString::Printf(
				TEXT("no asset at '%s' (not in the asset registry and not in memory). Check the path with EditorToolset.AssetToolset.FindAssets."),
				*ObjectPath);
			return Owner;
		}

		Owner.Asset = VibeUE::LoadAssetAnyState(ObjectPath);
		if (!Owner.Asset)
		{
			Owner.ErrorCode = TEXT("ASSET_NOT_FOUND");
			Owner.ErrorMessage = FString::Printf(TEXT("the asset at '%s' could not be loaded."), *ObjectPath);
			return Owner;
		}
		if (Owner.Asset->IsA<UWorld>())
		{
			Owner.Asset = nullptr;
			RefuseMap();
			return Owner;
		}

		Owner.WalkRoot = Owner.Asset;
		Owner.Blueprint = Cast<UBlueprint>(Owner.Asset);
		Owner.DataTable = Cast<UDataTable>(Owner.Asset);
		if (Owner.Blueprint)
		{
			Owner.WalkRoot = Owner.Blueprint->GeneratedClass ? Owner.Blueprint->GeneratedClass->GetDefaultObject() : nullptr;
			if (!Owner.WalkRoot)
			{
				Owner.ErrorCode = TEXT("ASSET_NOT_FOUND");
				Owner.ErrorMessage = FString::Printf(
					TEXT("Blueprint '%s' has no generated class, so it has no class defaults to read. Compile it first."), *ObjectPath);
			}
		}
		return Owner;
	}

	void WalkOwnerAsset(const FOwnerAsset& Owner, FWalkState& State)
	{
		State.Root = Owner.WalkRoot;
		State.VisitedObjects.Add(Owner.WalkRoot);
		FWalkCursor Cursor;
		Cursor.Owner = Owner.WalkRoot;
		WalkStruct(State, Owner.WalkRoot->GetClass(), Owner.WalkRoot, Cursor);

		// DataTable rows are not UPROPERTY storage: the table keeps them in a native map of row name -> struct memory.
		if (Owner.DataTable && Owner.DataTable->GetRowStruct())
		{
			for (const TPair<FName, uint8*>& Row : Owner.DataTable->GetRowMap())
			{
				if (State.bTruncated || !Row.Value)
				{
					continue;
				}
				FWalkCursor RowCursor;
				RowCursor.Owner = Owner.DataTable;
				RowCursor.DataTableRow = Row.Key;
				FPathSegment& Segment = RowCursor.Segments.AddDefaulted_GetRef();
				Segment.Name = TEXT("Rows");
				Segment.RawName = TEXT("Rows");
				Segment.Subscript = Row.Key.ToString();
				Segment.bHasSubscript = true;
				Segment.bQuoteSubscript = true;
				WalkStruct(State, Owner.DataTable->GetRowStruct(), Row.Value, RowCursor);
			}
		}
	}

	/** Why Target cannot go into Field; empty when it can. OutNote: something the check could not decide. */
	FString CheckDestinationClass(const FFoundField& Field, const FSoftObjectPath& NewPath, const FTargetLookup& Target, FString& OutNote)
	{
		FString Kind;
		FString DeclaredText;
		bool bClassReference = false;
		TArray<UClass*> Declared;
		GetDeclaredClasses(Field, Kind, bClassReference, Declared, DeclaredText);
		const FString FieldPath = Field.PathText();

		if (bClassReference)
		{
			// The target must be a class: a native one in memory, or a Blueprint's generated class (/Game/BP.BP_C).
			const UClass* TargetClass = Cast<UClass>(Target.InMemory);
			if (!TargetClass && !Target.bBlueprintGeneratedClass && Target.Data.IsValid())
			{
				TargetClass = Cast<UClass>(FindObject<UObject>(nullptr, *NewPath.GetWithoutSubPath().ToString()));
				if (!TargetClass)
				{
					const bool bIsBlueprint = ClassPathIsA(Target.Data.AssetClassPath, UBlueprint::StaticClass()) == EClassFit::Yes;
					return FString::Printf(
						TEXT("'%s' is a %s, not a class, and '%s' holds a class reference (%s).%s"),
						*NewPath.ToString(), *Target.Data.AssetClassPath.ToString(), *FieldPath, *Kind,
						bIsBlueprint ? *FString::Printf(TEXT(" For the Blueprint's class pass '%s_C'."), *NewPath.ToString()) : TEXT(""));
				}
			}
			if (Declared.Num() == 0)
			{
				return FString();
			}
			if (TargetClass)
			{
				return TargetClass->IsChildOf(Declared[0]) ? FString() : FString::Printf(
					TEXT("class '%s' does not derive from %s, which '%s' is declared to hold."),
					*NewPath.ToString(), *Declared[0]->GetPathName(), *FieldPath);
			}
			// An unloaded Blueprint class: its native parent is a registry tag.
			FString NativeParentText;
			if (Target.Data.GetTagValue(FBlueprintTags::NativeParentClassPath, NativeParentText))
			{
				const UClass* NativeParent = FindObject<UClass>(nullptr, *FPackageName::ExportTextPathToObjectPath(NativeParentText));
				if (NativeParent && Declared[0]->IsNative())
				{
					return NativeParent->IsChildOf(Declared[0]) ? FString() : FString::Printf(
						TEXT("Blueprint class '%s' derives from %s, not from %s, which '%s' is declared to hold."),
						*NewPath.ToString(), *NativeParent->GetPathName(), *Declared[0]->GetPathName(), *FieldPath);
				}
			}
			OutNote = FString::Printf(
				TEXT("The class of '%s' could not be checked against %s without loading it; the path was written as given."),
				*NewPath.ToString(), *Declared[0]->GetPathName());
			return FString();
		}

		if (Declared.Num() == 0)
		{
			return FString();
		}
		if (NewPath.IsSubobject())
		{
			OutNote = FString::Printf(
				TEXT("'%s' names a sub-object: the asset registry confirms only its package and top-level asset, not the sub-object or its class."),
				*NewPath.ToString());
			return FString();
		}
		if (Target.InMemory && !Target.Data.IsValid())
		{
			for (const UClass* Class : Declared)
			{
				if (Target.InMemory->IsA(Class))
				{
					return FString();
				}
			}
			return FString::Printf(TEXT("'%s' is a %s, and '%s' is declared to hold %s."),
				*NewPath.ToString(), *Target.InMemory->GetClass()->GetPathName(), *FieldPath, *DeclaredText);
		}

		bool bUnknown = false;
		for (const UClass* Class : Declared)
		{
			const EClassFit Fit = ClassPathIsA(Target.Data.AssetClassPath, Class);
			if (Fit == EClassFit::Yes)
			{
				return FString();
			}
			bUnknown |= Fit == EClassFit::Unknown;
		}
		if (bUnknown)
		{
			OutNote = FString::Printf(
				TEXT("The class of '%s' (%s) is not loaded and the registry has no ancestry for it, so it was not checked against %s."),
				*NewPath.ToString(), *Target.Data.AssetClassPath.ToString(), *DeclaredText);
			return FString();
		}
		return FString::Printf(TEXT("'%s' is a %s, and '%s' is declared to hold %s."),
			*NewPath.ToString(), *Target.Data.AssetClassPath.ToString(), *FieldPath, *DeclaredText);
	}

	/** Write one field through the editor's change route: Modify, PreEditChange, the value, PostEditChangeChainProperty. */
	void WriteFieldWithNotify(const FFoundField& Field, const FSoftObjectPath& NewPath, UDataTable* DataTable)
	{
		if (DataTable && !Field.DataTableRow.IsNone())
		{
			FDataTableEditorUtils::BroadcastPreChange(DataTable, FDataTableEditorUtils::EDataTableChangeInfo::RowData);
			Field.Write(NewPath);
			DataTable->HandleDataTableChanged(Field.DataTableRow);
			FDataTableEditorUtils::BroadcastPostChange(DataTable, FDataTableEditorUtils::EDataTableChangeInfo::RowData);
			return;
		}

		FPropertyAccessChangeNotify Notify;
		Notify.ChangeType = EPropertyChangeType::ValueSet;
		Notify.ChangedObject = Field.Owner;
		Notify.NotifyMode = EPropertyAccessChangeNotifyMode::Always;
		Notify.ElementIndicesMap = Field.ElementIndices;
		for (FProperty* Property : Field.Chain)
		{
			Notify.ChangedPropertyChain.AddTail(Property);
		}
		const bool bHasChain = Field.Chain.Num() > 0;
		if (bHasChain)
		{
			Notify.ChangedPropertyChain.SetActiveMemberPropertyNode(Field.Chain[0]);
			Notify.ChangedPropertyChain.SetActivePropertyNode(Field.Chain.Last());
			PropertyAccessUtil::EmitPreChangeNotify(&Notify, false);
		}
		Field.Write(NewPath);
		if (bHasChain)
		{
			PropertyAccessUtil::EmitPostChangeNotify(&Notify, false);
		}
	}
}

FVibeUESoftReferenceList UAssetDiscoveryService::ListSoftReferences(
	const FString& AssetPath, const FString& ReferencedClass, const FString& TargetPath, const FString& PropertyPath)
{
	using namespace VibeUESoftReferences;
	FVibeUESoftReferenceList Result;

	// Arguments first: a wrong filter should not cost a load.
	UClass* FilterClass = nullptr;
	if (!ReferencedClass.TrimStartAndEnd().IsEmpty())
	{
		FilterClass = FindClassByNameOrPath(ReferencedClass);
		if (!FilterClass)
		{
			VibeUE::RaiseToolError(TEXT("ListSoftReferences"), FString::Printf(
				TEXT("ReferencedClass '%s' names no loaded class. Pass a class name (World) or a class path (/Script/Engine.World), or leave it empty."),
				*ReferencedClass));
			return Result;
		}
	}
	const FString TargetText = TargetPath.TrimStartAndEnd();
	const bool bFilterTarget = !TargetText.IsEmpty();
	const bool bFilterNull = bFilterTarget && IsNullText(TargetText);
	FString FilterObjectPath;
	if (bFilterTarget && !bFilterNull && !NormalizeObjectPath(TargetText, FilterObjectPath))
	{
		VibeUE::RaiseToolError(TEXT("ListSoftReferences"), FString::Printf(
			TEXT("TargetPath '%s' is not a package or object path. Pass /Game/Maps/L_A, /Game/Maps/L_A.L_A, or None for null fields."),
			*TargetPath));
		return Result;
	}
	TArray<FPathSegment> Pattern;
	if (!ParsePath(PropertyPath, Pattern))
	{
		VibeUE::RaiseToolError(TEXT("ListSoftReferences"), FString::Printf(
			TEXT("PropertyPath '%s' is not a property path. Write it like Levels, Levels.Map or Levels[2].Map."), *PropertyPath));
		return Result;
	}

	const FOwnerAsset Owner = ResolveOwnerAsset(AssetPath);
	if (!Owner.ErrorCode.IsEmpty())
	{
		VibeUE::RaiseToolError(TEXT("ListSoftReferences"), Owner.ErrorCode + TEXT(": ") + Owner.ErrorMessage);
		return Result;
	}

	FWalkState State;
	WalkOwnerAsset(Owner, State);

	Result.Asset = Owner.WalkRoot->GetPathName();
	Result.AssetClass = Owner.WalkRoot->GetClass()->GetPathName();
	Result.TotalFields = State.Fields.Num();
	Result.bTruncated = State.bTruncated;

	for (const FFoundField& Field : State.Fields)
	{
		if (!MatchesPattern(Field, Pattern))
		{
			continue;
		}
		const FSoftObjectPath Stored = Field.Read();
		if (bFilterTarget)
		{
			// The package alone also matches, so a sub-object reference into a map is found by the map's path.
			const bool bSamePackage = !bFilterNull && !Stored.IsNull()
				&& Stored.GetWithoutSubPath().ToString().Equals(FilterObjectPath, ESearchCase::IgnoreCase);
			if (!HoldsValue(Stored, bFilterNull, FilterObjectPath) && !bSamePackage)
			{
				continue;
			}
		}
		FVibeUESoftReferenceField Described = DescribeField(Field);
		if (FilterClass)
		{
			FString Kind;
			FString DeclaredText;
			bool bClassReference = false;
			TArray<UClass*> Declared;
			GetDeclaredClasses(Field, Kind, bClassReference, Declared, DeclaredText);
			bool bFits = false;
			if (!bClassReference)
			{
				for (const UClass* Class : Declared)
				{
					bFits |= Class->IsChildOf(FilterClass);
				}
				if (!bFits && !Described.TargetClass.IsEmpty())
				{
					bFits = ClassPathIsA(FTopLevelAssetPath(Described.TargetClass), FilterClass) == EClassFit::Yes
						&& FilterClass != UObject::StaticClass();
				}
			}
			else
			{
				// A class reference fits when the classes it may hold are FilterClass or below.
				for (const UClass* Class : Declared)
				{
					bFits |= Class->IsChildOf(FilterClass);
				}
			}
			if (!bFits)
			{
				continue;
			}
		}
		if (Result.Fields.Num() >= MaxListedFields)
		{
			Result.bTruncated = true;
			break;
		}
		Result.Fields.Add(MoveTemp(Described));
	}

	if (Owner.Blueprint)
	{
		Result.Note = TEXT("A Blueprint: these are its class defaults. ReplaceSoftReferences does not write class defaults; ")
			TEXT("write one with EditorToolset.ObjectToolset.SetProperties (the same property path, value {\"refPath\": \"<path>\"}).");
	}
	else if (Owner.DataTable)
	{
		Result.Note = Owner.DataTable->GetRowStruct()
			? TEXT("A DataTable: rows are listed as Rows[\"RowName\"].Field and ReplaceSoftReferences takes those paths.")
			: TEXT("A DataTable with no row struct: it has no rows to read.");
	}
	if (State.bTruncated)
	{
		Result.Note += FString::Printf(TEXT("%sThe walk stopped at its limit (%d fields, %d sub-objects): narrow it with PropertyPath."),
			Result.Note.IsEmpty() ? TEXT("") : TEXT(" "), MaxWalkedFields, MaxWalkedObjects);
	}
	else if (Result.bTruncated)
	{
		Result.Note += FString::Printf(TEXT("%sOnly the first %d matching fields are listed: narrow with PropertyPath, TargetPath or ReferencedClass."),
			Result.Note.IsEmpty() ? TEXT("") : TEXT(" "), MaxListedFields);
	}
	return Result;
}

FVibeUESoftReferenceReplaceResult UAssetDiscoveryService::ReplaceSoftReferences(
	const FString& AssetPath, const FString& ExpectedValue, const FString& NewValue, const FString& PropertyPath,
	bool bPreview, bool bReplaceAllMatches)
{
	using namespace VibeUESoftReferences;
	FVibeUESoftReferenceReplaceResult Result;
	Result.bPreview = bPreview;
	if (!bPreview)
	{
		VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.replace_soft_references");
	}

	const auto Refuse = [&Result](const TCHAR* Code, const FString& Message) -> FVibeUESoftReferenceReplaceResult&
	{
		Result.bSuccess = false;
		Result.ChangedCount = 0;
		Result.ErrorCode = Code;
		Result.ErrorMessage = Message;
		return Result;
	};

	// --- Arguments.
	const FString ExpectedText = ExpectedValue.TrimStartAndEnd();
	const FString NewText = NewValue.TrimStartAndEnd();
	if (ExpectedText.IsEmpty())
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"),
			TEXT("ExpectedValue is required: pass the Value ListSoftReferences returned for the field (\"None\" for a null field). ")
			TEXT("It is what stops this call from overwriting a field someone else changed."));
	}
	if (NewText.IsEmpty())
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"),
			TEXT("NewValue is required: pass the new target's path, or \"None\" to clear the field on purpose."));
	}
	const bool bExpectNull = IsNullText(ExpectedText);
	const bool bNewNull = IsNullText(NewText);
	FString ExpectedObjectPath;
	FString NewObjectPath;
	if (!bExpectNull && !NormalizeObjectPath(ExpectedText, ExpectedObjectPath))
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"), FString::Printf(
			TEXT("ExpectedValue '%s' is not a package or object path. Pass /Game/Maps/L_A, /Game/Maps/L_A.L_A, or None."), *ExpectedValue));
	}
	if (!bNewNull && !NormalizeObjectPath(NewText, NewObjectPath))
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"), FString::Printf(
			TEXT("NewValue '%s' is not a package or object path. Pass /Game/Maps/L_B, /Game/Maps/L_B.L_B, or None."), *NewValue));
	}
	Result.NewValue = bNewNull ? FString(TEXT("None")) : NewObjectPath;
	if ((bExpectNull && bNewNull) || (!bExpectNull && !bNewNull && ExpectedObjectPath.Equals(NewObjectPath, ESearchCase::IgnoreCase)))
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"), TEXT("ExpectedValue and NewValue are the same: there is nothing to replace."));
	}
	TArray<FPathSegment> Pattern;
	if (!ParsePath(PropertyPath, Pattern))
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"), FString::Printf(
			TEXT("PropertyPath '%s' is not a property path. Write it like Levels[2].Map, or Levels.Map for every row."), *PropertyPath));
	}
	if (bExpectNull && Pattern.Num() == 0)
	{
		return Refuse(TEXT("INVALID_ARGUMENTS"),
			TEXT("ExpectedValue None with no PropertyPath would match every empty soft reference of the asset. ")
			TEXT("Name the field (Levels[3].Map) or a scope (Levels.Map)."));
	}

	// --- The owning asset.
	const FOwnerAsset Owner = ResolveOwnerAsset(AssetPath);
	if (!Owner.ErrorCode.IsEmpty())
	{
		return Refuse(*Owner.ErrorCode, Owner.ErrorMessage);
	}
	Result.Asset = Owner.WalkRoot->GetPathName();
	if (Owner.Blueprint)
	{
		return Refuse(TEXT("BLUEPRINT_DEFAULTS"), FString::Printf(
			TEXT("'%s' is a Blueprint: its soft references are class defaults, which this call does not write (instances that ")
			TEXT("inherit the default would not follow). Use EditorToolset.ObjectToolset.SetProperties on the Blueprint with ")
			TEXT("{\"<PropertyPath>\": {\"refPath\": \"%s\"}}; it stores a soft reference as a path without loading it. ")
			TEXT("ListSoftReferences gives the property paths."),
			*Owner.Asset->GetPathName(), bNewNull ? TEXT("<path>") : *NewObjectPath));
	}

	FWalkState State;
	WalkOwnerAsset(Owner, State);

	// --- Which fields.
	TArray<const FFoundField*> InScope;
	for (const FFoundField& Field : State.Fields)
	{
		if (MatchesPattern(Field, Pattern))
		{
			InScope.Add(&Field);
		}
	}
	if (InScope.Num() == 0)
	{
		TArray<const FFoundField*> All;
		for (const FFoundField& Field : State.Fields)
		{
			All.Add(&Field);
		}
		FString Message = FString::Printf(TEXT("'%s' has no soft reference field at '%s'. "), *Result.Asset, *PropertyPath);
		if (All.Num() > 0)
		{
			Message += FString::Printf(TEXT("Its soft reference fields: %s."), *NamePaths(All));
		}
		else if (Owner.DataTable && !Owner.DataTable->GetRowStruct())
		{
			Message += TEXT("It is a DataTable with no row struct.");
		}
		else
		{
			Message += TEXT("It holds no soft reference at all (hard object references are not listed: read those with EditorToolset.ObjectToolset.GetProperties).");
		}
		return Refuse(TEXT("PROPERTY_NOT_FOUND"), Message);
	}

	TArray<const FFoundField*> Matching;
	for (const FFoundField* Field : InScope)
	{
		if (HoldsValue(Field->Read(), bExpectNull, ExpectedObjectPath))
		{
			Matching.Add(Field);
		}
	}
	const FString ScopeText = Pattern.Num() > 0 ? FString::Printf(TEXT("at '%s'"), *PropertyPath) : FString(TEXT("in the asset"));
	const FString ExpectedShown = bExpectNull ? FString(TEXT("None")) : ExpectedObjectPath;
	if (Matching.Num() == 0)
	{
		TArray<FString> Held;
		for (int32 Index = 0; Index < InScope.Num() && Index < MaxNamedInMessage; ++Index)
		{
			const FSoftObjectPath Stored = InScope[Index]->Read();
			Held.Add(FString::Printf(TEXT("%s = %s"), *InScope[Index]->PathText(), Stored.IsNull() ? TEXT("None") : *Stored.ToString()));
			Result.Matches.Add(DescribeField(*InScope[Index]));
		}
		return Refuse(TEXT("STALE_EXPECTED_VALUE"), FString::Printf(
			TEXT("no soft reference field %s holds '%s' (%d field(s) there). They hold: %s%s. Nothing was written: ")
			TEXT("read the asset again with ListSoftReferences and pass the Value it returns."),
			*ScopeText, *ExpectedShown, InScope.Num(), *FString::Join(Held, TEXT("; ")),
			InScope.Num() > MaxNamedInMessage ? TEXT("; ...") : TEXT("")));
	}

	Result.MatchCount = Matching.Num();
	for (const FFoundField* Field : Matching)
	{
		if (Result.Matches.Num() < MaxListedFields)
		{
			Result.Matches.Add(DescribeField(*Field));
		}
	}
	if (Matching.Num() > 1 && !bReplaceAllMatches)
	{
		return Refuse(TEXT("AMBIGUOUS"), FString::Printf(
			TEXT("%d soft reference fields %s hold '%s': %s. Nothing was written. Name one with PropertyPath, ")
			TEXT("or pass bReplaceAllMatches=true to change them all."),
			Matching.Num(), *ScopeText, *ExpectedShown, *NamePaths(Matching)));
	}
	for (const FFoundField* Field : Matching)
	{
		if (!Field->ReadOnlyReason.IsEmpty())
		{
			return Refuse(TEXT("READ_ONLY_FIELD"), FString::Printf(TEXT("'%s' is %s Nothing was written."),
				*Field->PathText(), *Field->ReadOnlyReason));
		}
	}

	// --- The destination, from the registry: never loaded.
	const FSoftObjectPath NewPath = bNewNull ? FSoftObjectPath() : FSoftObjectPath(NewObjectPath);
	FString Note;
	if (!bNewNull)
	{
		const FTargetLookup Target = LookUpTarget(NewPath);
		if (Target.bRedirected && Target.Data.IsValid())
		{
			return Refuse(TEXT("DESTINATION_IS_REDIRECTOR"), FString::Printf(
				TEXT("'%s' is an ObjectRedirector to '%s'. Pass that path as NewValue."), *NewObjectPath, *Target.RedirectsTo));
		}
		if (!Target.bFound)
		{
			return Refuse(TEXT("DESTINATION_NOT_FOUND"), FString::Printf(
				TEXT("NewValue '%s' is not in the asset registry and not in memory%s. Nothing was written. ")
				TEXT("Check the path with EditorToolset.AssetToolset.FindAssets; an asset must be saved or created before it can be referenced."),
				*NewObjectPath,
				Target.bRedirected ? *FString::Printf(TEXT(" (a CoreRedirect maps it to '%s')"), *Target.RedirectsTo) : TEXT("")));
		}
		for (const FFoundField* Field : Matching)
		{
			FString FieldNote;
			const FString WrongClass = CheckDestinationClass(*Field, NewPath, Target, FieldNote);
			if (!WrongClass.IsEmpty())
			{
				return Refuse(TEXT("DESTINATION_WRONG_CLASS"), WrongClass + TEXT(" Nothing was written."));
			}
			if (Note.IsEmpty())
			{
				Note = FieldNote;
			}
		}
	}

	UPackage* Package = Owner.Asset->GetOutermost();
	if (bPreview)
	{
		Result.bSuccess = true;
		Result.bPackageDirty = Package && Package->IsDirty();
		Result.ErrorMessage = Note;
		return Result;
	}

	// --- The write: one undo transaction, the editor's change notifications, the package left dirty.
	{
		const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "ReplaceSoftReferences", "Replace Soft References"));
		TSet<UObject*> Modified;
		for (const FFoundField* Field : Matching)
		{
			UObject* FieldOwner = Field->Owner ? Field->Owner : Owner.Asset;
			if (!Modified.Contains(FieldOwner))
			{
				FieldOwner->Modify();
				Modified.Add(FieldOwner);
			}
			WriteFieldWithNotify(*Field, NewPath, Owner.DataTable);
			++Result.ChangedCount;
		}
		Owner.Asset->MarkPackageDirty();
	}

	Result.bSuccess = true;
	Result.bPackageDirty = Package && Package->IsDirty();
	Result.ErrorMessage = Note;
	return Result;
}
