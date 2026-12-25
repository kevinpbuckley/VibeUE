"""Shared fixtures of the capture regression tests (capture_no_clobber_regression.py, its live twin
capture_no_clobber_live_regression.py, capture_poses_paths_regression.py): PNG bytes, file stamps and listings, and a
result recorder whose cases list the checks an exception skipped as not run. Pure Python; no editor needed.
"""

import hashlib
import os
import struct
import zlib

OLD_TIME = 1_000_000_000
SIGNATURE = b"\x89PNG\r\n\x1a\n"


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)


def ihdr(width, height, depth=8, colour=2, interlace=0):
    return chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, 0, 0, interlace))


def png(width, height, text="", idat=None, header=None, value=0x80):
    """A complete 8-bit RGB PNG of width x height (every row filter 0, every byte `value`) carrying `text` in a tEXt
    chunk. idat replaces the IDAT payload and header the IHDR chunk, to build broken files."""
    raw = b"".join(b"\x00" + bytes([value]) * (width * 3) for _ in range(height))
    return (SIGNATURE + (header if header is not None else ihdr(width, height))
            + chunk(b"tEXt", b"marker\x00" + text.encode("utf-8"))
            + chunk(b"IDAT", zlib.compress(raw) if idat is None else idat) + chunk(b"IEND", b""))


def png_size(path):
    """(width, height) from the IHDR of a file that starts like a PNG and ends with an IEND chunk, else None. The
    tests' own reader: independent of the code under test."""
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError:
        return None
    if data[:8] != SIGNATURE or data[12:16] != b"IHDR" or data[-12:] != chunk(b"IEND", b""):
        return None
    return struct.unpack(">II", data[16:24])


def marker(path):
    """The tEXt marker of a PNG made by png(), or None."""
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError:
        return None
    at = data.find(b"tEXtmarker\x00")
    if at < 0:
        return None
    return data[at + 11:at + 4 + struct.unpack(">I", data[at - 4:at])[0]].decode("utf-8")


def make_old(path, text="old"):
    """A small PNG at path, dated OLD_TIME: the image a capture must not destroy."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(png(4, 4, text))
    os.utime(path, (OLD_TIME, OLD_TIME))


def stamp(paths, key=None):
    """{key(path): (sha256, mtime), or None when the file is absent}; only FileNotFoundError counts as absent."""
    out = {}
    for path in paths:
        name = key(path) if key else path
        try:
            with open(path, "rb") as handle:
                out[name] = (hashlib.sha256(handle.read()).hexdigest(), os.stat(path).st_mtime)
        except FileNotFoundError:
            out[name] = None
    return out


def listing(folder):
    try:
        return sorted(os.listdir(folder))
    except FileNotFoundError:
        return None


def error_text(exc):
    return None if exc is None else "{}: {}".format(type(exc).__name__, exc)


class Results(object):
    """passed / failed / not_run lists and per-check details (expected and actual, for every check)."""

    def __init__(self, echo=True):
        self.passed, self.failed, self.not_run, self.details = [], [], [], {}
        self.echo = echo

    def check(self, name, expected, actual):
        ok = expected == actual
        (self.passed if ok else self.failed).append(name)
        self.details[name] = {"expected": repr(expected), "actual": repr(actual)}
        if self.echo:
            more = "" if ok else "\n      expected {!r}\n      actual   {!r}".format(expected, actual)
            print("{}  {}{}".format("PASS" if ok else "FAIL", name, more))
        return ok

    def skip(self, *names):
        for name in names:
            self.not_run.append(name)
            if self.echo:
                print("SKIP  {}".format(name))

    def case(self, label, *names):
        return _Case(self, label, names)

    def expect(self, *names):
        """Checks that must be recorded by finish(): any not made by then is listed as not run (a phase that stopped
        before reaching its cases)."""
        self._expected = getattr(self, "_expected", []) + list(names)

    def finish(self):
        seen = set(self.passed) | set(self.failed) | set(self.not_run)
        self.skip(*[n for n in getattr(self, "_expected", []) if n not in seen])
        self._expected = []

    def as_dict(self):
        return {"passed": list(self.passed), "failed": list(self.failed), "not_run": list(self.not_run),
                "details": dict(self.details)}


class _Case(object):
    """A group of checks declared up front:

        with results.case("2 bad buffer", "raises", "old files kept") as case:
            case.check("raises", ...)

    An exception inside the block (Exception only: a cancellation goes on) is caught: the first declared check not
    yet made fails with the error and the rest are recorded as not run, so the totals always cover every declared
    check. Declared checks never made without an exception (a platform skip) are recorded as not run as well."""

    def __init__(self, results, label, names):
        self.results, self.label, self.names, self.done = results, label, list(names), set()

    def name(self, short):
        assert short in self.names, (self.label, short)
        return "{}: {}".format(self.label, short)

    def check(self, short, expected, actual):
        self.done.add(short)
        return self.results.check(self.name(short), expected, actual)

    def __enter__(self):
        return self

    def __exit__(self, kind, exc, tb):
        left = [n for n in self.names if n not in self.done]
        if exc is not None and not isinstance(exc, Exception):
            return False
        if exc is not None and left:
            self.results.check(self.name(left[0]), "the case to run to here", error_text(exc))
            left = left[1:]
        elif exc is not None:
            self.results.check("{}: ran to its end".format(self.label), "no exception", error_text(exc))
        self.results.skip(*[self.name(n) for n in left])
        return exc is not None
