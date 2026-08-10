#!/usr/bin/env python3
"""Small dependency-free reader for the minidump streams needed by V2 diagnostics."""

from __future__ import annotations

import argparse
import pathlib
import struct


THREAD_LIST_STREAM = 3
MODULE_LIST_STREAM = 4
MEMORY_LIST_STREAM = 5
EXCEPTION_STREAM = 6
SYSTEM_INFO_STREAM = 7
MEMORY64_LIST_STREAM = 9


class MiniDump:
    def __init__(self, path: pathlib.Path) -> None:
        self.path = path
        self.data = path.read_bytes()
        if self.data[:4] != b"MDMP":
            raise ValueError(f"{path} is not a minidump")
        count, directory_rva = struct.unpack_from("<II", self.data, 8)
        self.streams: dict[int, tuple[int, int]] = {}
        for index in range(count):
            stream_type, size, rva = struct.unpack_from(
                "<III", self.data, directory_rva + index * 12
            )
            self.streams[stream_type] = (rva, size)
        self.modules = self._read_modules()
        self.memory = self._read_memory_ranges()

    def _stream(self, stream_type: int) -> tuple[int, int] | None:
        return self.streams.get(stream_type)

    def _read_string(self, rva: int) -> str:
        byte_count = struct.unpack_from("<I", self.data, rva)[0]
        return self.data[rva + 4 : rva + 4 + byte_count].decode(
            "utf-16-le", errors="replace"
        )

    def _read_modules(self) -> list[tuple[int, int, str]]:
        stream = self._stream(MODULE_LIST_STREAM)
        if stream is None:
            return []
        rva, _ = stream
        count = struct.unpack_from("<I", self.data, rva)[0]
        modules: list[tuple[int, int, str]] = []
        cursor = rva + 4
        for _ in range(count):
            base, size = struct.unpack_from("<QI", self.data, cursor)
            name_rva = struct.unpack_from("<I", self.data, cursor + 20)[0]
            modules.append((base, size, self._read_string(name_rva)))
            cursor += 108
        return modules

    def _read_memory_ranges(self) -> list[tuple[int, int, int]]:
        ranges: list[tuple[int, int, int]] = []
        stream = self._stream(MEMORY_LIST_STREAM)
        if stream is not None:
            rva, _ = stream
            count = struct.unpack_from("<I", self.data, rva)[0]
            cursor = rva + 4
            for _ in range(count):
                start, size, data_rva = struct.unpack_from("<QII", self.data, cursor)
                ranges.append((start, size, data_rva))
                cursor += 16
        stream = self._stream(MEMORY64_LIST_STREAM)
        if stream is not None:
            rva, _ = stream
            count, data_rva = struct.unpack_from("<QQ", self.data, rva)
            cursor = rva + 16
            current_data_rva = data_rva
            for _ in range(count):
                start, size = struct.unpack_from("<QQ", self.data, cursor)
                ranges.append((start, size, current_data_rva))
                current_data_rva += size
                cursor += 16
        return ranges

    def read_virtual(self, address: int, size: int) -> bytes | None:
        for start, length, data_rva in self.memory:
            if start <= address and address + size <= start + length:
                offset = data_rva + address - start
                return self.data[offset : offset + size]
        return None

    def module_for(self, address: int) -> tuple[int, int, str] | None:
        for module in self.modules:
            if module[0] <= address < module[0] + module[1]:
                return module
        return None

    def exception(self) -> dict[str, int | list[int]]:
        stream = self._stream(EXCEPTION_STREAM)
        if stream is None:
            raise ValueError("minidump has no exception stream")
        rva, _ = stream
        thread_id = struct.unpack_from("<I", self.data, rva)[0]
        code, flags = struct.unpack_from("<II", self.data, rva + 8)
        address = struct.unpack_from("<Q", self.data, rva + 24)[0]
        parameter_count = struct.unpack_from("<I", self.data, rva + 32)[0]
        parameters = list(
            struct.unpack_from("<" + "Q" * parameter_count, self.data, rva + 40)
        )
        context_size, context_rva = struct.unpack_from("<II", self.data, rva + 160)
        context = self.data[context_rva : context_rva + context_size]
        result: dict[str, int | list[int]] = {
            "thread": thread_id,
            "code": code,
            "flags": flags,
            "address": address,
            "parameters": parameters,
            "context_size": context_size,
        }
        if context_size >= 204:
            for name, offset in {
                "edi": 156,
                "esi": 160,
                "ebx": 164,
                "edx": 168,
                "ecx": 172,
                "eax": 176,
                "ebp": 180,
                "eip": 184,
                "eflags": 192,
                "esp": 196,
            }.items():
                result[name] = struct.unpack_from("<I", context, offset)[0]
        return result


def format_address(dump: MiniDump, address: int) -> str:
    module = dump.module_for(address)
    if module is None:
        return f"0x{address:08X}"
    base, _, name = module
    return f"0x{address:08X} {pathlib.PureWindowsPath(name).name}+0x{address - base:X}"


def inspect(path: pathlib.Path) -> None:
    dump = MiniDump(path)
    exception = dump.exception()
    print(f"=== {path} ===")
    print(
        f"exception=0x{int(exception['code']):08X} "
        f"thread={exception['thread']} "
        f"at={format_address(dump, int(exception['address']))}"
    )
    parameters = exception["parameters"]
    if isinstance(parameters, list) and parameters:
        rendered = ", ".join(f"0x{value:X}" for value in parameters)
        print(f"exception_parameters=[{rendered}]")
    register_names = ("eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp", "eip")
    if "eip" in exception:
        print(
            "registers="
            + " ".join(f"{name}={int(exception[name]):08X}" for name in register_names)
        )
        esp = int(exception["esp"])
        stack = dump.read_virtual(esp, 0x800)
        if stack is not None:
            print("stack_module_candidates:")
            seen: set[tuple[int, int]] = set()
            for offset in range(0, len(stack) - 3, 4):
                value = struct.unpack_from("<I", stack, offset)[0]
                module = dump.module_for(value)
                if module is None:
                    continue
                key = (offset, value)
                if key in seen:
                    continue
                seen.add(key)
                print(f"  esp+0x{offset:03X}: {format_address(dump, value)}")
                if len(seen) >= 48:
                    break
    print("relevant_modules:")
    for base, size, name in dump.modules:
        lower = name.lower()
        if any(token in lower for token in ("isaac", "steamclient", "lua5", "tractor")):
            print(f"  0x{base:08X}-0x{base + size:08X} {name}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("dump", nargs="+", type=pathlib.Path)
    args = parser.parse_args()
    for path in args.dump:
        inspect(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
