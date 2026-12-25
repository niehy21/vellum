"""ctypes declarations for vellum/c/vellum.h."""

from __future__ import annotations

import ctypes as ct
import os
from pathlib import Path
import sys
from typing import Callable


class VellumError(Exception):
    """A native operation failed at the given byte offset."""

    def __init__(self, code: int, offset: int, message: str) -> None:
        self.code = code
        self.offset = offset
        self.message = message
        super().__init__(message)


def _library_path() -> Path:
    if sys.platform == "win32":
        names = ("vellum_c.dll", "libvellum_c.dll")
    elif sys.platform == "darwin":
        names = ("libvellum_c.dylib",)
    else:
        names = ("libvellum_c.so",)

    override = os.environ.get("VELLUM_LIB_PATH")
    if override:
        path = Path(override).expanduser().resolve()
        if not path.is_dir():
            return path
        directories = [path]
    else:
        package = Path(__file__).resolve().parent
        directories = [package]
        if package.parent.parts[-2:] == ("bindings", "python"):
            build = package.parents[2] / "build"
            # Both Ninja build trees and multi-config generators.
            directories.extend([build, *build.glob("*"), *build.glob("*/*")])

    candidates = [d / name for d in directories for name in names if (d / name).is_file()]
    if not candidates:
        raise ImportError("Build vellum_c and set VELLUM_LIB_PATH to its shared library")
    return max(candidates, key=lambda file: file.stat().st_mtime_ns)


class Error(ct.Structure):
    _fields_ = [("code", ct.c_int32), ("offset", ct.c_size_t), ("message", ct.c_char_p)]


class Buffer(ct.Structure):
    _fields_ = [("data", ct.POINTER(ct.c_uint8)), ("size", ct.c_size_t)]


class Pixmap(ct.Structure):
    _fields_ = [
        ("width", ct.c_uint32), ("height", ct.c_uint32),
        ("rgba", ct.POINTER(ct.c_uint8)), ("rgba_size", ct.c_size_t),
    ]


class WriteOptions(ct.Structure):
    _fields_ = [
        ("classic", ct.c_int32), ("objstm", ct.c_int32),
        ("compress", ct.c_int32), ("uncompress", ct.c_int32),
        ("qdf", ct.c_int32), ("linearize", ct.c_int32),
        ("decrypt", ct.c_int32), ("encrypt_bits", ct.c_int32),
        ("user_password", ct.c_char_p), ("owner_password", ct.c_char_p),
    ]


class Handle(ct.c_void_p):
    """Opaque vellum_doc_t pointer."""


try:
    lib = ct.CDLL(str(_library_path()))
except OSError as exc:
    raise ImportError(f"Could not load vellum_c or its dependencies: {exc}") from exc


def _declare(name: str, result: object, *args: object) -> None:
    fn = getattr(lib, "vellum_" + name)
    fn.argtypes = list(args)
    fn.restype = result


def _operation(name: str, *args: object) -> None:
    _declare("doc_" + name, ct.c_int32, *args, ct.POINTER(Error))


_int = ct.c_int32
_str = ct.c_char_p
_buf = ct.POINTER(Buffer)
_options = ct.POINTER(WriteOptions)
_declare("version", _str)
_declare("error_free", None, ct.POINTER(Error))
_declare("buffer_free", None, _buf)
_declare("pixmap_free", None, ct.POINTER(Pixmap))
_declare("write_options_default", WriteOptions)
_declare("doc_close", None, Handle)
_declare("doc_is_encrypted", ct.c_int, Handle)
_operation("open_file", _str, _str, ct.POINTER(Handle))
_operation("open_memory", ct.c_void_p, ct.c_size_t, _str, ct.POINTER(Handle))
_operation("page_count", Handle, ct.POINTER(ct.c_size_t))
_operation("extract_text", Handle, _int, _buf)
_operation("extract_markdown", Handle, _int, _buf)
_operation("extract_text_json", Handle, _int, _buf)
_operation("render_page_pixmap", Handle, _int, ct.c_double, ct.POINTER(Pixmap))
_operation("render_page_png", Handle, _int, ct.c_double, _buf)
_operation("render_page_svg", Handle, _int, _buf)
_operation("check_json", Handle, _buf)
_operation("check_linearization_json", Handle, _buf)
_operation("check_pdfa_json", Handle, _int, _buf)
_operation("verify_signatures_json", Handle, _buf)
_operation("redact", Handle, _int, ct.c_double, ct.c_double, ct.c_double, ct.c_double)
_operation("rotate_page", Handle, _int, _int, _int)
_operation("flatten_forms", Handle, ct.POINTER(ct.c_size_t))
_operation("save_file", Handle, _str, _options)
_operation("save_memory", Handle, _options, _buf)


def call(operation: Callable[..., int], *args: object) -> None:
    error = Error()
    try:
        status = operation(*args, ct.byref(error))
        if status:
            message = (error.message or b"Vellum operation failed").decode("utf-8", "replace")
            raise VellumError(status, error.offset, message)
    finally:
        lib.vellum_error_free(ct.byref(error))
