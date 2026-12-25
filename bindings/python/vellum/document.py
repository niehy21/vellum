"""Document operations with Python-owned outputs and zero-based page indices."""

from __future__ import annotations

from _thread import LockType
import ctypes as ct
import json
import os
from threading import Lock
from types import TracebackType
from typing import Any, Callable, NamedTuple, Optional, Union
from weakref import finalize

from . import _native
from ._native import lib

_Path = Union[str, os.PathLike[str]]
_Password = Optional[Union[str, bytes]]
_Option = Union[bool, int, str, bytes, None]


class Pixmap(NamedTuple):
    """Top-down, straight RGBA8 pixels with no row padding."""

    width: int
    height: int
    rgba: bytes


def _cstring(value: object) -> bytes:
    if isinstance(value, str):
        value = value.encode("utf-8")
    if not isinstance(value, bytes):
        raise TypeError("Expected str or bytes")
    if b"\0" in value:
        raise ValueError("Paths and passwords cannot contain NUL")
    return value


def _int32(value: object) -> int:
    # ctypes silently wraps large integers, which could edit a different page.
    if not isinstance(value, int):
        raise TypeError("Expected an integer")
    if not -(2**31) <= value < 2**31:
        raise OverflowError("Integer outside the signed 32-bit range")
    return value


def _selection(page: Optional[int]) -> int:
    return -1 if page is None else _int32(page)


def _write_options(opts: dict[str, _Option]) -> _native.WriteOptions:
    result = lib.vellum_write_options_default()
    for key, value in opts.items():
        if key in ("user_password", "owner_password"):
            value = None if value is None else _cstring(value)
        elif key == "encrypt_bits":
            value = _int32(value)
        elif key in ("classic", "objstm", "compress", "uncompress", "qdf", "linearize", "decrypt"):
            if not isinstance(value, bool):
                raise TypeError(f"{key} must be a bool")
        else:
            raise TypeError(f"Unknown write option: {key}")
        setattr(result, key, value)
    return result


class Document:
    """A PDF opened by Document.open() or Document.from_bytes(). Supports context management."""

    _handle: _native.Handle
    _lock: LockType
    _release: finalize

    def __init__(self) -> None:
        raise TypeError("Use Document.open() or Document.from_bytes()")

    @classmethod
    def _open(cls, operation: Callable[..., int], *args: object) -> Document:
        doc = cls.__new__(cls)
        doc._handle = _native.Handle()
        # CDLL releases the GIL. Serialize access to lazy caches and close per handle.
        doc._lock = Lock()
        # Register cleanup before acquiring a handle. Native close accepts NULL.
        doc._release = finalize(doc, lib.vellum_doc_close, doc._handle)
        _native.call(operation, *args, ct.byref(doc._handle))
        return doc

    @classmethod
    def open(cls, path: _Path, password: _Password = None) -> Document:
        """Open a UTF-8 path. Password strings use UTF-8, bytes pass through verbatim."""
        secret = None if password is None else _cstring(password)
        return cls._open(lib.vellum_doc_open_file, _cstring(os.fspath(path)), secret)

    @classmethod
    def from_bytes(cls, data: Union[bytes, bytearray, memoryview],
                   password: _Password = None) -> Document:
        """Open an independent copy of a PDF in memory."""
        if not isinstance(data, (bytes, bytearray, memoryview)):
            raise TypeError("Expected PDF bytes")
        blob = bytes(data)
        secret = None if password is None else _cstring(password)
        return cls._open(lib.vellum_doc_open_memory, blob, len(blob), secret)

    def close(self) -> None:
        """Release the native document. Repeated calls are safe."""
        with self._lock:
            self._release()

    def __enter__(self) -> Document:
        self._require_open()
        return self

    def __exit__(self, exc_type: Optional[type[BaseException]], exc: Optional[BaseException],
                 tb: Optional[TracebackType]) -> None:
        self.close()

    def _require_open(self) -> None:
        if not self._release.alive:
            raise ValueError("Document is closed")

    def _call(self, operation: Callable[..., int], *args: object) -> None:
        with self._lock:
            self._require_open()
            _native.call(operation, self._handle, *args)

    def _buffer(self, operation: Callable[..., int], *args: object) -> bytes:
        out = _native.Buffer()
        try:
            self._call(operation, *args, ct.byref(out))
            return ct.string_at(out.data, out.size) if out.size else b""
        finally:
            lib.vellum_buffer_free(ct.byref(out))

    @property
    def page_count(self) -> int:
        count = ct.c_size_t()
        self._call(lib.vellum_doc_page_count, ct.byref(count))
        return count.value

    @property
    def is_encrypted(self) -> bool:
        with self._lock:
            self._require_open()
            return bool(lib.vellum_doc_is_encrypted(self._handle))

    def extract_text(self, page: Optional[int] = None) -> str:
        """Extract one page or all pages in reading order."""
        return self._buffer(lib.vellum_doc_extract_text, _selection(page)).decode("utf-8")

    def extract_markdown(self, page: Optional[int] = None) -> str:
        return self._buffer(lib.vellum_doc_extract_markdown, _selection(page)).decode("utf-8")

    def extract_text_json(self, page: Optional[int] = None) -> dict[str, Any]:
        """Return parsed layout data, including words, glyphs and visual bounding boxes."""
        return json.loads(self._buffer(lib.vellum_doc_extract_text_json, _selection(page)))

    def render_png(self, page: int = 0, dpi: float = 150.0) -> bytes:
        return self._buffer(lib.vellum_doc_render_page_png, _int32(page), dpi)

    def render_svg(self, page: int = 0) -> str:
        return self._buffer(lib.vellum_doc_render_page_svg, _int32(page)).decode("utf-8")

    def render_pixmap(self, page: int = 0, dpi: float = 72.0) -> Pixmap:
        out = _native.Pixmap()
        try:
            self._call(lib.vellum_doc_render_page_pixmap, _int32(page), dpi, ct.byref(out))
            return Pixmap(out.width, out.height, ct.string_at(out.rgba, out.rgba_size))
        finally:
            lib.vellum_pixmap_free(ct.byref(out))

    def check(self) -> dict[str, Any]:
        return json.loads(self._buffer(lib.vellum_doc_check_json))

    def check_linearization(self) -> dict[str, Any]:
        return json.loads(self._buffer(lib.vellum_doc_check_linearization_json))

    def check_pdfa(self, level: str = "1b") -> dict[str, Any]:
        if level not in ("1b", "2b"):
            raise ValueError("PDF/A level must be '1b' or '2b'")
        return json.loads(self._buffer(lib.vellum_doc_check_pdfa_json, int(level[0])))

    def verify_signatures(self) -> dict[str, Any]:
        """Return signature integrity checks. Certificate trust is evaluated separately."""
        return json.loads(self._buffer(lib.vellum_doc_verify_signatures_json))

    def redact(self, page: int, x0: float, y0: float, x1: float, y1: float) -> None:
        """Remove content within visual coordinates measured from the top left."""
        self._call(lib.vellum_doc_redact, _int32(page), x0, y0, x1, y1)

    def rotate_page(self, page: int, angle: int, relative: bool = False) -> None:
        """Set or adjust clockwise rotation in multiples of 90 degrees."""
        if not isinstance(relative, bool):
            raise TypeError("relative must be a bool")
        self._call(lib.vellum_doc_rotate_page, _int32(page), _int32(angle), relative)

    def flatten_forms(self) -> int:
        """Bake forms into page content and return the number of appearances painted."""
        count = ct.c_size_t()
        self._call(lib.vellum_doc_flatten_forms, ct.byref(count))
        return count.value

    def save(self, path: _Path, **opts: _Option) -> None:
        """Write a PDF to disk using the options accepted by to_bytes()."""
        options = _write_options(opts)
        self._call(lib.vellum_doc_save_file, _cstring(os.fspath(path)), ct.byref(options))

    def to_bytes(self, **opts: _Option) -> bytes:
        """Write a full PDF with optional boolean flags classic, objstm, compress,
        uncompress, qdf, linearize and decrypt. Supply user_password, owner_password or encrypt_bits
        (40, 128 or 256) for encryption. Existing encryption is preserved by default.
        """
        options = _write_options(opts)
        return self._buffer(lib.vellum_doc_save_memory, ct.byref(options))
