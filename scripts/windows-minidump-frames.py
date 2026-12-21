#!/usr/bin/env python3
"""Print module-relative ARM64 exception frames without exporting dump contents."""
import pathlib
import struct
import sys


def dump_frames(path: pathlib.Path) -> None:
    data = path.read_bytes()
    if data[:4] != b"MDMP":
        return
    stream_count, directory = struct.unpack_from("<II", data, 8)
    streams = {}
    for index in range(stream_count):
        kind, size, offset = struct.unpack_from("<III", data, directory + index * 12)
        streams[kind] = (offset, size)
    if not all(kind in streams for kind in (3, 4, 6, 7)):
        print("Dump has no thread, module or exception records")
        return
    if struct.unpack_from("<H", data, streams[7][0])[0] != 12:
        print("Dump is not ARM64")
        return
    module_offset = streams[4][0]
    modules = []
    for index in range(struct.unpack_from("<I", data, module_offset)[0]):
        record = module_offset + 4 + index * 108
        base, size, _, _, name_offset = struct.unpack_from("<QIIII", data, record)
        name_size = struct.unpack_from("<I", data, name_offset)[0]
        name = pathlib.PureWindowsPath(data[name_offset + 4:name_offset + 4 + name_size].decode("utf-16le")).name
        modules.append((base, size, name))

    def resolve(address: int) -> str | None:
        for base, size, name in modules:
            if base <= address < base + size:
                return f"{name}+0x{address - base:x}"
        return None

    exception = streams[6][0]
    thread_id = struct.unpack_from("<I", data, exception)[0]
    code = struct.unpack_from("<I", data, exception + 8)[0]
    address = struct.unpack_from("<Q", data, exception + 24)[0]
    context_size, context = struct.unpack_from("<II", data, exception + 160)
    print(f"Exception 0x{code:08x} at {resolve(address) or 'unknown module'}")
    if context_size < 272:
        return
    fp, lr, sp, pc = struct.unpack_from("<QQQQ", data, context + 240)
    thread_offset = streams[3][0]
    for index in range(struct.unpack_from("<I", data, thread_offset)[0]):
        record = thread_offset + 4 + index * 48
        if struct.unpack_from("<I", data, record)[0] != thread_id:
            continue
        stack_base, stack_size, stack_offset = struct.unpack_from("<QII", data, record + 24)
        break
    else:
        return
    frames = [pc, lr]
    while len(frames) < 40 and stack_base <= fp <= stack_base + stack_size - 16:
        next_fp, return_address = struct.unpack_from("<QQ", data, stack_offset + fp - stack_base)
        frames.append(return_address)
        if next_fp <= fp or next_fp % 8:
            break
        fp = next_fp
    for index, frame in enumerate(frames):
        print(f"frame {index}: {resolve(frame) or 'unknown module'}")
    if len(frames) < 6 and stack_base <= sp < stack_base + stack_size:
        print("Additional libcef stack address candidates (unwinding unavailable):")
        seen = set()
        end = min(stack_base + stack_size, sp + 8192)
        for pointer in range(sp, end - 7, 8):
            value = struct.unpack_from("<Q", data, stack_offset + pointer - stack_base)[0]
            symbol = resolve(value)
            if symbol and symbol.startswith("libcef.dll+") and symbol not in seen:
                seen.add(symbol)
                print(symbol)
                if len(seen) >= 32:
                    break


if __name__ == "__main__":
    folder = pathlib.Path(sys.argv[1])
    dumps = list(folder.glob("*.dmp"))
    if not dumps:
        print("No renderer minidumps were collected")
    for index, dump in enumerate(dumps):
        print(f"Crash {index + 1}")
        try:
            dump_frames(dump)
        except (UnicodeError, struct.error, ValueError) as error:
            print(f"Could not decode dump metadata: {type(error).__name__}")
