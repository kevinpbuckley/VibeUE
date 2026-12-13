#!/usr/bin/env python3
# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Regression checks for terrain_data's joined paths (#762): action join_paths on a synthetic features file.

Needs a live UE 5.9 editor with this build of VibeUE, reached over MCP. No network and no API key: join_paths
only reads a file. Run it from outside the editor, always with the port of the editor under test:

    python scripts/tests/terrain_join_paths_regression.py --port <editor MCP port>

It writes its fixture files to a new temporary folder, calls terrain_data(action="join_paths", file=...) and reads
the <file>_joined.json it writes. Prints one line per check and exits 1 on any failure.

The fixture (centimetres, +X east, +Y south, in the layout of a get_map_features file):
  * a motorway along y = 0 cut by tiles into four fragments: two that meet end to end, one drawn the other way
    whose last vertices overlap the previous fragment (a tile buffer, 40 cm off its line), and a tile-edge piece
    that is in the file twice, once reversed;
  * a primary road that crosses the motorway on a bridge, with a tile cut exactly under the bridge (four ends at
    one point, two grades), and a second bridge that crosses a motorway vertex where nothing ends;
  * a fork: three secondary ends at one place, two of them a few centimetres off;
  * two independent residential roads 6 m apart;
  * a residential road with a 5 m gap between its two fragments;
  * a river with a side channel round an island (both its ends on the river), and a tributary of another class
    that ends 30 cm from the river.

Checked: the expected joined paths; every segment's points equal its source vertices (traceability) and every
line feature is in exactly one of paths, duplicates, skipped; the reversed copy is a duplicate; a branch node at
the fork and no join there; the bridge is not welded to the motorway (a crossing node, not connected) and no path
mixes grades; the parallel roads stay two paths; no step across the gap (it is listed in gaps); tees on the river;
the route between two anchors; identical output for shuffled feature order (with ids: everything but
feature_index; without ids: the geometry); join_tolerance_cm 10 (the overlap and the fork no longer join, and
show as gaps) and 600 (the gap is closed and says by how much); a get_water_features layout file; the errors.

Three cases found on live data (Enchanted Rock waterways) have their own small fixtures: a short tile piece that is
the only link between two fragments must stay a link and not be dropped as their copy; two fragments whose ends
have run past each other by less than the tolerance join without a step back; a route along a path of several
fragments is one leg whose length is the distance walked.
"""

import argparse
import copy
import json
import math
import os
import random
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import vibeue_client  # noqa: E402

ANCHOR_A = [-19000, 40100]
ANCHOR_B = [15050, 49000]
RESULTS = {"passed": [], "failed": []}


def check(name, ok, detail=""):
    RESULTS["passed" if ok else "failed"].append(name)
    print("{} {}{}".format("ok  " if ok else "FAIL", name, "" if ok or not detail else ": " + str(detail)))
    return ok


def equal(name, expected, actual):
    return check(name, expected == actual, "expected {!r}, got {!r}".format(expected, actual))


def points(pairs):
    return [{"x": float(x), "y": float(y), "z": 0.0} for x, y in pairs]


def road(osm_id, cls, pairs, name, **tags):
    all_tags = {"highway": cls}
    all_tags.update(tags)
    return {"osm_type": "way", "osm_id": osm_id, "name": name, "class": cls, "tags": all_tags, "width_m": 5.0,
            "points": [], "ue5_points": points(pairs)}


def water(osm_id, cls, pairs, name):
    return {"osm_type": "way", "osm_id": osm_id, "name": name, "class": cls, "tags": {"waterway": cls},
            "points": [], "ue5_points": points(pairs)}


def fixture():
    roads = [
        road(101, "motorway", [(-40000, 0), (-30000, 0)], "M1"),
        road(102, "motorway", [(-30000, 0), (-20000, 0), (-12000, 0), (-9000, 0)], "M1"),
        road(103, "motorway", [(20000, 0), (10000, 0), (0, 0), (-10500, 40), (-11000, 40)], "M1"),
        road(104, "motorway", [(20000, 0), (30000, 0), (40000, 0)], "M1"),
        road(105, "motorway", [(40000, 0), (30000, 0), (20000, 0)], "M1"),
        road(201, "primary", [(-30000, -15000), (-30000, -2000)], "Bridge Rd"),
        road(202, "primary", [(-30000, -2000), (-30000, 0)], "Bridge Rd", bridge="yes"),
        road(203, "primary", [(-30000, 0), (-30000, 2000)], "Bridge Rd", bridge="yes"),
        road(204, "primary", [(-30000, 2000), (-30000, 15000)], "Bridge Rd"),
        road(211, "primary", [(10000, -15000), (10000, -2000)], "Mill Rd"),
        road(212, "primary", [(10000, -2000), (10000, 2000)], "Mill Rd", bridge="yes"),
        road(213, "primary", [(10000, 2000), (10000, 15000)], "Mill Rd"),
        road(301, "secondary", [(0, -30000), (0, -20000)], "Fork Rd"),
        road(302, "secondary", [(-20, -19990), (-8000, -12000)], "Fork Rd West"),
        road(303, "secondary", [(30, -20010), (8000, -12000)], "Fork Rd East"),
        road(401, "residential", [(20000, 20000), (30000, 20000), (40000, 20000)], "North Lane"),
        road(402, "residential", [(20000, 20600), (30000, 20600), (40000, 20600)], "South Lane"),
        road(501, "residential", [(-40000, 30000), (-30000, 30000)], "Gap St"),
        road(502, "residential", [(-29500, 30000), (-20000, 30000)], "Gap St"),
    ]
    waters = [
        water(601, "river", [(-20000, 40000), (-10000, 40000), (0, 40000), (10000, 40000), (20000, 40000)], "Big River"),
        water(602, "river", [(-10000, 40000), (-5000, 42000), (5000, 42000), (10000, 40000)], "Big River"),
        water(603, "stream", [(15000, 50000), (15000, 40030)], "Side Creek"),
        # a polygon: not a line, never joined
        {"osm_type": "way", "osm_id": 604, "name": "Pond", "class": "pond", "tags": {"natural": "water"}, "rings": [],
         "ue5_rings": [points([(0, 60000), (100, 60000), (0, 60100), (0, 60000)])]},
    ]
    return {"alignment": "exact", "center": {"lng": -98.0, "lat": 30.0}, "map_size_km": 100, "min_spacing_m": 0,
            "features": {"roads": roads, "water": waters}, "counts": {"roads": len(roads), "water": len(waters)},
            "source": "fixture", "attribution": "synthetic fixture", "license": "none"}


class Harness(object):
    def __init__(self, client, folder):
        self.client = client
        self.folder = folder
        self.count = 0

    def tool(self, **arguments):
        """terrain_data over MCP. Returns the reply parsed from its JSON text."""
        result = self.client.rpc("tools/call", {"name": "terrain_data", "arguments": arguments})
        text = vibeue_client._result_text(result)
        try:
            return json.loads(text)
        except ValueError:
            raise SystemExit("terrain_data did not answer with JSON: {!r}".format(text[:400]))

    def write(self, data, name=None):
        self.count += 1
        path = os.path.join(self.folder, name or "fixture_{:02d}.json".format(self.count)).replace("\\", "/")
        with open(path, "w", encoding="utf-8") as handle:
            json.dump(data, handle)
        return path

    def join(self, data, **arguments):
        """Write data, join it, return (reply, joined document or None, source path)."""
        path = self.write(data)
        reply = self.tool(action="join_paths", file=path, **arguments)
        document = None
        if reply.get("success") and os.path.isfile(reply.get("file", "")):
            with open(reply["file"], encoding="utf-8") as handle:
                document = json.load(handle)
        return reply, document, path


def xy(path):
    return [(p["x"], p["y"]) for p in path["ue5_points"]]


def ids(path):
    return [s.get("feature_id") for s in path["segments"]]


def path_of(document, feature_id):
    found = [p for p in document["paths"] if feature_id in ids(p)]
    return found[0] if len(found) == 1 else None


def node_at(document, x, y, radius=100.0):
    return [n for n in document["nodes"] if math.hypot(n["x"] - x, n["y"] - y) <= radius]


def comparable(document, drop_ids=False):
    """The document without what legitimately differs between two input orders."""
    document = copy.deepcopy(document)
    document.pop("source_file", None)

    def walk(value):
        if isinstance(value, dict):
            value.pop("feature_index", None)
            if drop_ids:
                value.pop("feature_id", None)
            for child in value.values():
                walk(child)
        elif isinstance(value, list):
            for child in value:
                walk(child)
    walk(document)
    return json.dumps(document, sort_keys=True)


def geometry(document):
    return json.dumps([[p["kind"], p["class"], p["grade"], p["closed"], p["ue5_points"], p["distance_cm"]] for p in document["paths"]])


def check_traceability(label, data, document):
    """Every segment's points are its source vertices; every line feature is used exactly once."""
    problems = []
    used = {}
    for path in document["paths"]:
        source = data["features"][path["kind"]] if "features" in data else data[path["kind"]]
        total = 0.0
        for i, point in enumerate(path["ue5_points"]):
            if i:
                previous = path["ue5_points"][i - 1]
                total += math.hypot(point["x"] - previous["x"], point["y"] - previous["y"])
            if abs(total - path["distance_cm"][i]) > 1e-6:
                problems.append("path {} distance_cm[{}]".format(path["id"], i))
        if abs(total - path["length_cm"]) > 1e-6 or path["point_count"] != len(path["ue5_points"]):
            problems.append("path {} length or point_count".format(path["id"]))
        for n, segment in enumerate(path["segments"]):
            feature = source[segment["feature_index"]]
            key = (path["kind"], segment["feature_index"])
            used[key] = used.get(key, 0) + 1
            if feature.get("osm_id") is not None and segment.get("feature_id") != "way/{}".format(feature["osm_id"]):
                problems.append("path {} segment {} feature_id".format(path["id"], n))
            vertices = feature["ue5_points"][segment["first_vertex"]:segment["last_vertex"] + 1]
            if segment["reversed"]:
                vertices = vertices[::-1]
            mine = path["ue5_points"][segment["first_point"]:segment["last_point"] + 1]
            if [(p["x"], p["y"]) for p in vertices] != [(p["x"], p["y"]) for p in mine]:
                problems.append("path {} segment {} points are not its source vertices".format(path["id"], n))
            if segment["source_vertex_count"] != len(feature["ue5_points"]):
                problems.append("path {} segment {} source_vertex_count".format(path["id"], n))
            if abs(path["distance_cm"][segment["first_point"]] - segment["start_cm"]) > 1e-6 or \
                    abs(path["distance_cm"][segment["last_point"]] - segment["end_cm"]) > 1e-6:
                problems.append("path {} segment {} start_cm / end_cm".format(path["id"], n))
            if n == 0:
                if "join" in segment or segment["first_point"] != 0:
                    problems.append("path {} first segment".format(path["id"]))
            else:
                before = path["segments"][n - 1]
                join = segment.get("join") or {}
                if join.get("type") not in ("end", "overlap") or not (0.0 <= join.get("distance_cm", -1) <= document["tolerance_cm"]):
                    problems.append("path {} segment {} join {}".format(path["id"], n, join))
                if segment["first_point"] not in (before["last_point"], before["last_point"] + 1):
                    problems.append("path {} segment {} leaves points unowned".format(path["id"], n))
        if path["segments"][-1]["last_point"] != len(path["ue5_points"]) - 1:
            problems.append("path {} last segment".format(path["id"]))
    for entry in document["duplicates"] + document["skipped"]:
        key = (entry["kind"], entry["feature_index"])
        used[key] = used.get(key, 0) + 1
    kinds = data["features"] if "features" in data else {"waterways": data["waterways"]}
    for kind, features in kinds.items():
        for index, feature in enumerate(features):
            if "ue5_points" in feature and used.get((kind, index), 0) != 1:
                problems.append("{} feature {} is accounted for {} times".format(kind, index, used.get((kind, index), 0)))
    check(label + ": every segment traces to its source vertices, every line is accounted for once", not problems, problems[:6])


def run_default(harness, data):
    source_text = json.dumps(data)
    reply, document, path = harness.join(data, anchor_a=ANCHOR_A, anchor_b=ANCHOR_B)
    if not check("join_paths succeeds and writes <file>_joined.json",
                 reply.get("success") is True and document is not None and reply.get("file") == path[:-5] + "_joined.json", reply):
        return None
    with open(path, encoding="utf-8") as handle:
        equal("the source file is not rewritten", source_text, handle.read())
    equal("units", "cm", document.get("units"))
    equal("tolerance_cm is the default 100", 100, document.get("tolerance_cm"))
    equal("gap_report_cm", 1000, document.get("gap_report_cm"))
    check("origin and axes are stated", "x 0, y 0" in document.get("origin", "") and "+Y south" in document.get("axes", ""),
          (document.get("origin"), document.get("axes")))
    equal("source_file, center and attribution are carried over",
          (path, {"lng": -98.0, "lat": 30.0}, "synthetic fixture"),
          (document.get("source_file"), document.get("center"), document.get("attribution")))
    equal("counts per kind", {"roads": {"lines": 19, "paths": 14, "nodes": 6, "gaps": 3, "duplicates": 1, "skipped": 0},
                             "water": {"lines": 3, "paths": 3, "nodes": 3, "gaps": 0, "duplicates": 0, "skipped": 0}}, document.get("kinds"))
    equal("the reply carries the counts", (17, 9, 3, 1, 0), tuple(reply.get(k) for k in ("path_count", "node_count", "gap_count", "duplicate_count", "skipped_count")))
    equal("path ids are their positions", list(range(17)), [p["id"] for p in document["paths"]])
    check_traceability("default", data, document)

    # The motorway: tile cut, overlap with a reversed fragment, exact end, reversed duplicate.
    motorway = path_of(document, "way/101")
    if check("the motorway is one path", motorway is not None and motorway["class"] == "motorway" and motorway["grade"] == "ground"):
        equal("motorway fragments in order", ["way/101", "way/102", "way/103", "way/104"], ids(motorway))
        equal("motorway reversed flags", [False, False, True, False], [s["reversed"] for s in motorway["segments"]])
        equal("motorway points", [(float(x), 0.0) for x in (-40000, -30000, -20000, -12000, -9000, 0, 10000, 20000, 30000, 40000)], xy(motorway))
        equal("motorway distance_cm", [0.0, 10000.0, 20000.0, 28000.0, 31000.0, 40000.0, 50000.0, 60000.0, 70000.0, 80000.0], motorway["distance_cm"])
        equal("motorway vertex ranges (the overlap is trimmed from the reversed fragment)",
              [(0, 1, 2), (0, 3, 4), (0, 2, 5), (0, 2, 3)],
              [(s["first_vertex"], s["last_vertex"], s["source_vertex_count"]) for s in motorway["segments"]])
        equal("motorway joins", [None, {"type": "end", "distance_cm": 0.0}, {"type": "overlap", "distance_cm": 40.0}, {"type": "end", "distance_cm": 0.0}],
              [s.get("join") for s in motorway["segments"]])
        equal("motorway segment distances", [(0.0, 10000.0), (10000.0, 31000.0), (40000.0, 60000.0), (60000.0, 80000.0)],
              [(s["start_cm"], s["end_cm"]) for s in motorway["segments"]])
        equal("motorway orientation: most of its length is drawn west to east", ("majority", False, 80000.0, ["M1"]),
              (motorway["orientation"], motorway["closed"], motorway["length_cm"], motorway["names"]))
    equal("the reversed copy of the tile-edge piece is a duplicate of the other copy",
          [("way/105", ["way/104"], True)],
          [(d.get("feature_id"), [c.get("feature_id") for c in d["covered_by"]], d.get("reversed")) for d in document["duplicates"]])

    # The fork.
    fork = node_at(document, 0, -20000)
    if check("one node at the fork", len(fork) == 1, fork):
        arms = [path_of(document, i) for i in ("way/301", "way/302", "way/303")]
        equal("the fork is a branch node", ("branch", True, []), (fork[0]["type"], fork[0]["connected"], fork[0]["through"]))
        check("the three arms are three single-fragment paths that end at the node",
              all(a is not None and len(a["segments"]) == 1 for a in arms) and len({a["id"] for a in arms}) == 3 and
              sorted((e["path"], e["end"]) for e in fork[0]["ends"]) == sorted([(arms[0]["id"], "end"), (arms[1]["id"], "start"), (arms[2]["id"], "start")]),
              fork[0])

    # The bridges.
    bridge = path_of(document, "way/202")
    if check("the bridge is its own path", bridge is not None):
        equal("bridge path", (["way/202", "way/203"], "primary", "bridge", 4000.0), (ids(bridge), bridge["class"], bridge["grade"], bridge["length_cm"]))
        crossing = node_at(document, -30000, 0)
        if check("one node where the tile cut falls under the bridge", len(crossing) == 1, crossing):
            equal("it is a crossing, not connected, with both paths passing through",
                  ("crossing", False, [], sorted([(motorway["id"], 10000.0), (bridge["id"], 2000.0)])),
                  (crossing[0]["type"], crossing[0]["connected"], crossing[0]["ends"], sorted((t["path"], t["at_cm"]) for t in crossing[0]["through"])))
        approaches = [path_of(document, "way/201"), path_of(document, "way/204")]
        south, north = node_at(document, -30000, -2000), node_at(document, -30000, 2000)
        check("the bridge meets its approach roads at junction nodes (grade changes, no join)",
              len(south) == 1 and len(north) == 1 and south[0]["type"] == "junction" and north[0]["type"] == "junction" and
              sorted((e["path"], e["end"]) for e in south[0]["ends"]) == sorted([(approaches[0]["id"], "end"), (bridge["id"], "start")]) and
              sorted((e["path"], e["end"]) for e in north[0]["ends"]) == sorted([(approaches[1]["id"], "start"), (bridge["id"], "end")]),
              (south, north))
    mill = path_of(document, "way/212")
    check("the second bridge crosses a motorway vertex without a node or a join",
          mill is not None and ids(mill) == ["way/212"] and mill["grade"] == "bridge" and not node_at(document, 10000, 0), mill and ids(mill))
    grades = {}
    for kind in data["features"]:
        for index, feature in enumerate(data["features"][kind]):
            tags = feature.get("tags") or {}
            grades[(kind, index)] = "bridge" if tags.get("bridge") == "yes" else "ground"
    check("no path mixes grades or classes",
          all(len({(grades[(p["kind"], s["feature_index"])], data["features"][p["kind"]][s["feature_index"]]["class"]) for s in p["segments"]}) == 1
              for p in document["paths"]))

    # The parallel roads and the gap.
    north_lane, south_lane = path_of(document, "way/401"), path_of(document, "way/402")
    check("the two roads 6 m apart stay two paths",
          north_lane is not None and south_lane is not None and north_lane["id"] != south_lane["id"] and
          ids(north_lane) == ["way/401"] and ids(south_lane) == ["way/402"])
    gap_a, gap_b = path_of(document, "way/501"), path_of(document, "way/502")
    if check("the fragments either side of the 5 m gap stay two paths", gap_a is not None and gap_b is not None and gap_a["id"] != gap_b["id"]):
        equal("no point is added across the gap", ([(-40000.0, 30000.0), (-30000.0, 30000.0)], [(-29500.0, 30000.0), (-20000.0, 30000.0)]), (xy(gap_a), xy(gap_b)))
        gaps = sorted((g["from"]["path"], g["from"].get("end"), g["to"]["path"], g["to"].get("end"), g["distance_cm"]) for g in document["gaps"])
        equal("gaps lists the gap and the two near misses of the parallel roads",
              sorted([(gap_a["id"], "end", gap_b["id"], "start", 500.0),
                      (north_lane["id"], "start", south_lane["id"], "start", 600.0),
                      (north_lane["id"], "end", south_lane["id"], "end", 600.0)]), gaps)
    longest_step = max(max([b - a for a, b in zip(p["distance_cm"], p["distance_cm"][1:])]) for p in document["paths"])
    check("no path has a step that is not a source segment (the longest is the 13 km approach road)", longest_step == 13000.0, longest_step)

    # The river, its island channel and the tributary.
    river, channel, creek = path_of(document, "way/601"), path_of(document, "way/602"), path_of(document, "way/603")
    if check("river, side channel and tributary are three paths", None not in (river, channel, creek) and len({river["id"], channel["id"], creek["id"]}) == 3):
        tees = sorted((n["type"], n["ends"][0]["path"], n["ends"][0]["end"], n["through"][0]["path"], n["through"][0]["at_cm"], n["through"][0].get("tee"))
                      for n in document["nodes"] if n["kind"] == "water")
        equal("both ends of the side channel and the tributary's end are tees on the river",
              sorted([("tee", channel["id"], "start", river["id"], 10000.0, True), ("tee", channel["id"], "end", river["id"], 30000.0, True),
                      ("tee", creek["id"], "end", river["id"], 35000.0, True)]), tees)
        route = document.get("route") or {}
        equal("route between the anchors: found, on the water paths", (True, "water"), (route.get("found"), route.get("kind")))
        equal("route legs: down the river to the tee, then up the tributary",
              [(river["id"], 1000.0, 35000.0, False), (creek["id"], 9970.0, 1000.0, True)],
              [(leg["path"], leg["from_cm"], leg["to_cm"], leg["reversed"]) for leg in route.get("legs", [])])
        equal("route points start and end at the snapped anchors",
              [(-19000.0, 40000.0), (-10000.0, 40000.0), (0.0, 40000.0), (10000.0, 40000.0), (15000.0, 40030.0), (15000.0, 49000.0)],
              [(p["x"], p["y"]) for p in route.get("ue5_points", [])])
        check("route length and distance_cm", abs(route.get("length_cm", 0) - (34000.0 + math.hypot(5000, 30) - 5000 + 8970.0)) < 1e-6 and
              route["distance_cm"][0] == 0.0 and route["distance_cm"][-1] == route["length_cm"], route.get("length_cm"))
        equal("route anchors report where they snapped", [(river["id"], 1000.0, 100.0), (creek["id"], 1000.0, 50.0)],
              [(a["path"], a["at_cm"], a["snap_distance_cm"]) for a in route.get("anchors", [])])
        equal("the reply repeats the route without its points", (True, 2, False), ((reply.get("route") or {}).get("found"), len((reply.get("route") or {}).get("legs", [])), "ue5_points" in (reply.get("route") or {})))
    equal("the reply lists the longest paths first", [80000.0, 40000.0], [row["length_cm"] for row in reply.get("longest_paths", [])[:2]])
    return document


def run_shuffles(harness, data, base):
    """Reordered input: identical output (feature_index aside); without ids, identical geometry."""
    wanted = comparable(base)
    different = []
    for seed in range(1, 7):
        shuffled = copy.deepcopy(data)
        rng = random.Random(seed)
        for features in shuffled["features"].values():
            rng.shuffle(features)
        reply, document, _ = harness.join(shuffled, anchor_a=ANCHOR_A, anchor_b=ANCHOR_B)
        if document is None or comparable(document) != wanted:
            different.append(seed)
        elif seed == 1:
            check_traceability("shuffled", shuffled, document)
    check("six shuffled feature orders give the same paths, nodes, gaps, duplicates and route", not different, different)

    anonymous = copy.deepcopy(data)
    for features in anonymous["features"].values():
        for feature in features:
            feature["osm_type"] = None
            feature["osm_id"] = None
    reply, plain, _ = harness.join(anonymous)
    if not check("a file without feature ids joins", plain is not None, reply):
        return
    equal("without ids the geometry is the same as with ids", geometry(base), geometry(plain))
    check("without ids no segment claims an id", all("feature_id" not in s for p in plain["paths"] for s in p["segments"]))
    different = []
    for seed in range(1, 7):
        shuffled = copy.deepcopy(anonymous)
        rng = random.Random(100 + seed)
        for features in shuffled["features"].values():
            rng.shuffle(features)
        reply, document, _ = harness.join(shuffled)
        if document is None or geometry(document) != geometry(plain) or comparable(document, drop_ids=True) != comparable(plain, drop_ids=True):
            different.append(seed)
    check("six shuffled orders without ids give the same geometry, nodes and gaps", not different, different)


def run_tolerances(harness, data):
    reply, tight, _ = harness.join(data, join_tolerance_cm=10)
    if check("join_tolerance_cm=10 joins", tight is not None, reply):
        equal("tolerance 10 is recorded", (10, 1000), (tight["tolerance_cm"], tight["gap_report_cm"]))
        west, east = path_of(tight, "way/102"), path_of(tight, "way/103")
        check("at 10 cm the 40 cm overlap is not joined: two motorway paths",
              west is not None and east is not None and west["id"] != east["id"] and ids(west) == ["way/101", "way/102"] and
              sorted(ids(east)) == ["way/103", "way/104"], (west and ids(west), east and ids(east)))
        misses = sorted(round(g["distance_cm"], 3) for g in tight["gaps"] if g["from"]["path"] in (west["id"], east["id"]))
        equal("and both overlapping ends are listed as gaps to the other path's line", [34.285, 40.0], misses)
        check("at 10 cm the fork is no node; its arms show as gaps", not node_at(tight, 0, -20000) and
              sorted(round(g["distance_cm"], 3) for g in tight["gaps"] if g["distance_cm"] < 31 and g["from"]["path"] not in (west["id"], east["id"])) == [22.361, 30.0],
              tight["gaps"])
        check_traceability("tolerance 10", data, tight)

    reply, loose, _ = harness.join(data, join_tolerance_cm=600)
    if check("join_tolerance_cm=600 joins", loose is not None, reply):
        street = path_of(loose, "way/501")
        if check("at 600 cm the 5 m gap is closed", street is not None and ids(street) == ["way/501", "way/502"], street and ids(street)):
            equal("the join says how far apart the ends were, and both end vertices are kept",
                  ({"type": "end", "distance_cm": 500.0}, [(-40000.0, 30000.0), (-30000.0, 30000.0), (-29500.0, 30000.0), (-20000.0, 30000.0)]),
                  (street["segments"][1].get("join"), xy(street)))
        equal("at 600 cm the road 6 m from another is taken for its copy (why the tolerance stays below the spacing of parallel roads)",
              [("way/105", ["way/104"]), ("way/402", ["way/401"])],
              sorted((d.get("feature_id"), [c.get("feature_id") for c in d["covered_by"]]) for d in loose["duplicates"]))
        check_traceability("tolerance 600", data, loose)


def run_water_layout(harness):
    """The layout get_water_features writes: waterways[], and its own coordinate note."""
    note = "+X=East +Y=North, landscape center at world origin."
    data = {"center": {"lng": 1.0, "lat": 2.0}, "map_size_km": 3, "ue5_coordinate_note": note, "water_bodies": [],
            "waterways": [
                {"name": "Brook", "class": "stream", "estimated_width_m": 8, "points": [], "ue5_points": points([(0, 0), (1000, 100), (2000, 0)])},
                {"name": "Brook", "class": "stream", "estimated_width_m": 8, "points": [], "ue5_points": points([(4000, 300), (3000, 100), (2000, 0)])},
                {"name": "", "class": "river", "estimated_width_m": 60, "points": [], "ue5_points": points([(2000, 0), (2000, -5000)])},
                {"name": "Dot", "class": "stream", "estimated_width_m": 8, "points": [], "ue5_points": points([(9000, 9000), (9000, 9000)])},
            ]}
    reply, document, _ = harness.join(data)
    if not check("a get_water_features layout joins", document is not None, reply):
        return
    equal("its kind is waterways and its axes are the file's own note", (["waterways"], note), (sorted(document["kinds"]), document["axes"]))
    brook = [p for p in document["paths"] if p["class"] == "stream"]
    equal("the two stream fragments join through the junction with the river, in the direction the longer one was drawn",
          [([(4000.0, 300.0), (3000.0, 100.0), (2000.0, 0.0), (1000.0, 100.0), (0.0, 0.0)], [False, True], [1, 0], ["Brook"])],
          [(xy(p), [s["reversed"] for s in p["segments"]], [s["feature_index"] for s in p["segments"]], p["names"]) for p in brook])
    junction = node_at(document, 2000, 0)
    equal("the river of another class ends at a junction node on the stream",
          [("junction", [{"path": 0, "end": "start"}], [{"path": 1, "at_cm": brook[0]["segments"][0]["end_cm"]}])] if brook else None,
          [(n["type"], n["ends"], n["through"]) for n in junction])
    equal("a feature with one distinct point is skipped, with the reason",
          [(3, "fewer than two distinct points")], [(s["feature_index"], s["reason"]) for s in document["skipped"]])
    check("segments carry no feature_id when the file has none", all("feature_id" not in s for p in document["paths"] for s in p["segments"]))
    check_traceability("water layout", data, document)


def run_live_cases(harness, data):
    """Shapes that real tile data has and the main fixture does not."""
    # A short piece over the place where two fragments stop 3 m apart: all its vertices and midpoints lie on one
    # or the other, but nothing else connects the two.
    link = {"features": {"roads": [
        road(701, "tertiary", [(0, 70000), (10000, 70000)], "Link Rd"),
        road(702, "tertiary", [(10300, 70000), (20000, 70000)], "Link Rd"),
        road(703, "tertiary", [(9000, 70005), (9900, 70005), (10250, 70005), (11000, 70005)], "Link Rd"),
    ]}}
    reply, document, _ = harness.join(link)
    if check("a file with a linking piece joins", document is not None, reply):
        equal("the piece that links two fragments is kept as the link, not dropped as their copy",
              ([["way/701", "way/703", "way/702"]], [], []),
              ([ids(p) for p in document["paths"]], document["duplicates"], document["gaps"]))
        equal("its path uses each fragment's own vertices once, in order",
              [(0.0, 70000.0), (10000.0, 70000.0), (10250.0, 70005.0), (11000.0, 70005.0), (20000.0, 70000.0)], xy(document["paths"][0]))
        check_traceability("linking piece", link, document)
    # At 200 cm both fragments are near every part of the piece, but they still stop 3 m apart: it is still the link.
    reply, document, _ = harness.join(link, join_tolerance_cm=200)
    equal("and it stays the link at a tolerance at which the two fragments still do not meet",
          ([["way/701", "way/703", "way/702"]], [], []),
          ([ids(p) for p in (document or {}).get("paths", [])], (document or {}).get("duplicates"), (document or {}).get("gaps")))
    # The same piece where the two fragments do meet: now it is a copy.
    copy_case = copy.deepcopy(link)
    copy_case["features"]["roads"][1]["ue5_points"] = points([(10000, 70000), (20000, 70000)])
    reply, document, _ = harness.join(copy_case)
    if check("a file with a copied piece joins", document is not None, reply):
        equal("over two fragments that meet, the same piece is their copy",
              ([["way/701", "way/702"]], [("way/703", ["way/701", "way/702"])]),
              ([ids(p) for p in document["paths"]], [(d.get("feature_id"), [c.get("feature_id") for c in d["covered_by"]]) for d in document["duplicates"]]))

    # Ends 54 cm apart that have run 50 cm past each other.
    lap = {"features": {"roads": [
        road(711, "tertiary", [(0, 0), (10000, 0)], "Lap Rd"),
        road(712, "tertiary", [(9950, 20), (15000, 20), (20000, 20)], "Lap Rd"),
    ]}}
    reply, document, _ = harness.join(lap)
    if check("a file with a short overlap joins", document is not None and len(document["paths"]) == 1, reply):
        path = document["paths"][0]
        equal("an overlap shorter than the tolerance is trimmed: the path never steps back",
              ([(0.0, 0.0), (10000.0, 0.0), (15000.0, 20.0), (20000.0, 20.0)], {"type": "overlap", "distance_cm": 20.0}, (1, 2, 3)),
              (xy(path), path["segments"][1].get("join"), tuple(path["segments"][1][k] for k in ("first_vertex", "last_vertex", "source_vertex_count"))))
        check_traceability("short overlap", lap, document)

    # A route along the motorway of the main fixture: four fragments, an overlap and a crossing node on the way.
    reply = harness.tool(action="join_paths", file=harness.write(data), anchor_a=[-39000, 10], anchor_b=[39000, -10])
    route = reply.get("route") or {}
    with open(reply.get("file", ""), encoding="utf-8") as handle:
        document = json.load(handle)
    motorway = path_of(document, "way/101")
    equal("a route along a path of several fragments is one leg, and its length is the distance walked",
          (True, [(motorway["id"], 1000.0, 79000.0, False)], 78000.0, 10),
          (route.get("found"), [(leg["path"], leg["from_cm"], leg["to_cm"], leg["reversed"]) for leg in route.get("legs", [])],
           route.get("length_cm"), len(document["route"]["ue5_points"])))


def run_errors(harness, data):
    path = harness.write(data)
    missing = harness.tool(action="join_paths")
    equal("join_paths without file", (False, "MISSING_PARAMS"), (missing.get("success"), missing.get("error")))
    absent = harness.tool(action="join_paths", file=os.path.join(harness.folder, "no_such_file.json").replace("\\", "/"))
    equal("join_paths on a missing file", (False, "FILE_NOT_FOUND"), (absent.get("success"), absent.get("error")))
    one_anchor = harness.tool(action="join_paths", file=path, anchor_a="0,0")
    equal("one anchor without the other", (False, "INVALID_PARAMS"), (one_anchor.get("success"), one_anchor.get("error")))
    bad_anchor = harness.tool(action="join_paths", file=path, anchor_a="here", anchor_b="0,0")
    equal("an anchor that is not x,y", (False, "INVALID_PARAMS"), (bad_anchor.get("success"), bad_anchor.get("error")))
    negative = harness.tool(action="join_paths", file=path, join_tolerance_cm=-1)
    equal("a negative tolerance", (False, "INVALID_PARAMS"), (negative.get("success"), negative.get("error")))
    check("a refused call writes no joined file", not os.path.exists(path[:-5] + "_joined.json"))
    no_lines = harness.tool(action="join_paths", file=harness.write({"features": {"buildings": [{"class": "yes", "ue5_rings": []}]}}))
    equal("a file without line features", (False, "NO_LINES"), (no_lines.get("success"), no_lines.get("error")))
    other = harness.tool(action="join_paths", file=harness.write({"hello": 1}))
    equal("a JSON file that is not a features file", (False, "INVALID_FILE"), (other.get("success"), other.get("error")))
    # String anchors and an explicit save_path
    target = os.path.join(harness.folder, "elsewhere.json").replace("\\", "/")
    text = harness.tool(action="join_paths", file=path, anchor_a="-19000,40100", anchor_b="15050, 49000", save_path=target)
    check("anchors as \"x,y\" text and save_path", text.get("success") is True and text.get("file") == target and os.path.isfile(target) and
          (text.get("route") or {}).get("found") is True and not os.path.exists(path[:-5] + "_joined.json"), text)
    unconnected = harness.tool(action="join_paths", file=path, anchor_a=[-39000, 10], anchor_b=[-30010, 1000])
    route = unconnected.get("route") or {}
    check("a route from the motorway to the bridge over it is refused: they are not connected",
          unconnected.get("success") is True and route.get("found") is False and "not connected" in route.get("reason", ""), route)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("--port", type=int, help="MCP port of the editor under test (never another project's editor)")
    target.add_argument("--url", help="full MCP endpoint instead of --port")
    parser.add_argument("--project", help="project folder of that editor (enables the client's health-signal checks)")
    parser.add_argument("--timeout", type=float, default=120.0)
    parser.add_argument("--keep", action="store_true", help="keep the temporary fixture folder and print its path")
    args = parser.parse_args(argv)
    vibeue_client.use_utf8_output()
    client = vibeue_client.Client(args.url or "http://127.0.0.1:{}/mcp".format(args.port), timeout=args.timeout, project=args.project)
    folder = tempfile.mkdtemp(prefix="vibeue_join_paths_")
    harness = Harness(client, folder)
    data = fixture()
    try:
        base = run_default(harness, data)
        if base is not None:
            run_shuffles(harness, data, base)
            run_tolerances(harness, data)
        run_water_layout(harness)
        run_live_cases(harness, data)
        run_errors(harness, data)
    finally:
        if args.keep:
            print("fixture folder kept: {}".format(folder))
        else:
            for name in os.listdir(folder):
                os.remove(os.path.join(folder, name))
            os.rmdir(folder)
    print("{} passed, {} failed{}".format(len(RESULTS["passed"]), len(RESULTS["failed"]),
                                         "" if not RESULTS["failed"] else ": " + "; ".join(RESULTS["failed"])))
    return 1 if RESULTS["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
