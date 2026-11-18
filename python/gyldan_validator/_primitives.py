"""Bindings to the pinned regex and Unicode primitives."""

import ctypes
from functools import lru_cache
import os
from pathlib import Path
import sys
import unicodedata


@lru_cache(maxsize=1)
def _library():
    path = os.environ.get("GYLDAN_VALIDATOR_NATIVE")
    if path is None:
        filename = {
            "win32": "gyldan_validator.dll",
            "darwin": "libgyldan_validator.dylib",
        }.get(sys.platform, "libgyldan_validator.so")
        path = str(Path(__file__).resolve().parent / "_native" / filename)
    lib = ctypes.CDLL(path)
    lib.gyldan_validator_identifier.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    lib.gyldan_validator_identifier.restype = ctypes.c_int
    lib.gyldan_validator_regex_compile.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_int)
    ]
    lib.gyldan_validator_regex_compile.restype = ctypes.c_void_p
    lib.gyldan_validator_regex_full_match.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t
    ]
    lib.gyldan_validator_regex_full_match.restype = ctypes.c_int
    lib.gyldan_validator_regex_release.argtypes = [ctypes.c_void_p]
    lib.gyldan_validator_regex_release.restype = None
    return lib


# The hard keywords in the Python 3.13 identifier profile.
_KEYWORDS = frozenset(
    """False None True and as assert async await break class continue def del
    elif else except finally for from global if import in is lambda nonlocal
    not or pass raise return try while with yield""".split()
)


def identifier(text):
    if unicodedata.unidata_version == "15.1.0":
        return (
            text not in _KEYWORDS
            and text.isidentifier()
            and unicodedata.is_normalized("NFKC", text)
        )
    data = text.encode("utf-8")
    status = _library().gyldan_validator_identifier(data, len(data))
    if status < 0:
        raise RuntimeError("validator identifier primitive failed")
    return bool(status)


class PatternError(ValueError):
    def __init__(self, limit):
        self.limit = limit
        super().__init__("regex exceeds resource limits" if limit else "invalid regex")


class Regex:
    def __init__(self, pattern):
        self._lib = _library()
        status = ctypes.c_int()
        data = pattern.encode("utf-8")
        self._handle = self._lib.gyldan_validator_regex_compile(
            data, len(data), ctypes.byref(status)
        )
        if self._handle:
            return
        if status.value in (1, 2):
            raise PatternError(status.value == 2)
        raise RuntimeError("validator regex compilation failed")

    def __del__(self):
        handle = getattr(self, "_handle", None)
        if handle:
            self._lib.gyldan_validator_regex_release(handle)

    def full_match(self, text):
        data = text.encode("utf-8")
        status = self._lib.gyldan_validator_regex_full_match(self._handle, data, len(data))
        if status < 0:
            raise RuntimeError("validator regex evaluation failed")
        return bool(status)
