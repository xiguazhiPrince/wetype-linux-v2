#!/usr/bin/env python3
"""按 vmaddr 反汇编 WeType x86_64 切片的一小段。

官方映像是 fat Mach-O，objdump 不能直接吃；本工具按
    slice_offset + (vmaddr - __TEXT.vmaddr)
算出文件偏移，截取指定长度后交给 objdump
``-b binary -m i386:x86-64 --adjust-vma=<vmaddr>``。

示例（S05 用来还原配置结构体的调用点）：
    python3 tools/disasm.py --app "$APP" --va 0x1002b5260 --length 0xc00
    python3 tools/disasm.py --app "$APP" --va 0x1008ec630 --length 0x500

只读：不写文件、不联网、不依赖第三方库。
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import tempfile

MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
CPU_TYPE_X86_64 = 0x01000007
LC_SEGMENT_64 = 0x19
SEGMENT_COMMAND_64_SIZE = 72
TEXT_SEGMENT_NAME = b"__TEXT"


class ToolError(Exception):
    """命令行可诊断的错误。"""


def resolve_app(app: str) -> str:
    path = os.path.abspath(os.path.expanduser(app))
    if os.path.isdir(path):
        path = os.path.join(path, "Contents", "MacOS", "WeType")
    if not os.path.isfile(path):
        raise ToolError(f"找不到 Mach-O 文件: {path}")
    return path


def slice_view(handle, arch: str) -> tuple[int, int]:
    """返回 (切片文件偏移, 切片大小)。只支持小端 64 位切片。"""
    handle.seek(0)
    head = handle.read(8)
    if len(head) < 8:
        raise ToolError("文件太小")
    magic = struct.unpack_from(">I", head, 0)[0]

    if magic in (FAT_MAGIC, FAT_MAGIC_64):
        nfat = struct.unpack_from(">I", head, 4)[0]
        if nfat == 0 or nfat > 64:
            raise ToolError(f"fat 头损坏: nfat={nfat}")
        entry_size = 32 if magic == FAT_MAGIC_64 else 20
        handle.seek(8)
        table = handle.read(entry_size * nfat)
        for index in range(nfat):
            pos = index * entry_size
            if magic == FAT_MAGIC_64:
                cputype, _sub, offset, size, _align, _res = struct.unpack_from(
                    ">IIQQII", table, pos
                )
            else:
                cputype, _sub, offset, size, _align = struct.unpack_from(
                    ">IIIII", table, pos
                )
            wanted = CPU_TYPE_X86_64 if arch == "x86_64" else None
            if wanted is not None and cputype == wanted:
                return offset, size
        raise ToolError(f"fat 二进制里没有 {arch} 切片")
    if magic != MH_MAGIC_64:
        raise ToolError("不是 64 位小端 Mach-O（或 fat 头）")
    size = os.fstat(handle.fileno()).st_size
    return 0, size


def text_vmaddr(handle, slice_offset: int) -> int:
    handle.seek(slice_offset)
    header = handle.read(32)
    if len(header) < 32 or struct.unpack_from("<I", header, 0)[0] != MH_MAGIC_64:
        raise ToolError("切片不是 64 位小端 Mach-O")
    ncmds, sizeofcmds = struct.unpack_from("<II", header, 16)
    body = handle.read(sizeofcmds)
    pos = 0
    for _ in range(ncmds):
        if pos + 8 > len(body):
            break
        cmd, cmdsize = struct.unpack_from("<II", body, pos)
        if cmdsize < 8 or pos + cmdsize > len(body):
            break
        if cmd == LC_SEGMENT_64 and cmdsize >= SEGMENT_COMMAND_64_SIZE:
            name = body[pos + 8 : pos + 24].split(b"\0", 1)[0]
            if name == TEXT_SEGMENT_NAME:
                return struct.unpack_from("<Q", body, pos + 24)[0]
        pos += cmdsize
    raise ToolError("没有找到 __TEXT 段")


def parse_hex(value: str) -> int:
    try:
        return int(value, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"非法地址: {value}") from exc


def run(args: argparse.Namespace) -> int:
    binary = resolve_app(args.app)
    with open(binary, "rb") as handle:
        slice_offset, slice_size = slice_view(handle, args.arch)
        base = text_vmaddr(handle, slice_offset)
        if args.va < base:
            raise ToolError(
                f"vmaddr 0x{args.va:x} 小于 __TEXT 基址 0x{base:x}"
            )
        offset = slice_offset + (args.va - base)
        if offset + args.length > slice_offset + slice_size:
            available = slice_offset + slice_size - offset
            raise ToolError(
                f"越界: 只有 {available} 字节，请求 {args.length} 字节"
            )
        handle.seek(offset)
        payload = handle.read(args.length)

    with tempfile.NamedTemporaryFile(prefix="wetype-slice-", delete=True) as tmp:
        tmp.write(payload)
        tmp.flush()
        command = [
            "objdump",
            "-D",
            "-b",
            "binary",
            "-m",
            "i386:x86-64",
            f"--adjust-vma=0x{args.va:x}",
            tmp.name,
        ]
        try:
            result = subprocess.run(
                command, check=False, capture_output=True, text=True
            )
        except FileNotFoundError as exc:
            raise ToolError("找不到 objdump（需要 binutils）") from exc
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise ToolError("objdump 执行失败")
    # 去掉临时文件名和 section 头，输出与文档里的格式一致。
    lines = result.stdout.splitlines()
    sys.stdout.write("\n".join(lines) + "\n")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="disasm",
        description="按 vmaddr 反汇编 WeType x86_64 切片的指定区间（只读）。",
    )
    parser.add_argument(
        "--app", required=True, metavar="<bundle>", help=".app 目录或 Mach-O 文件"
    )
    parser.add_argument(
        "--va", required=True, type=parse_hex, metavar="0xADDR", help="起始虚拟地址"
    )
    parser.add_argument(
        "--length",
        type=parse_hex,
        default=0x400,
        metavar="N",
        help="反汇编字节数（默认 0x400）",
    )
    parser.add_argument(
        "--arch", default="x86_64", help="架构（默认 x86_64）"
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return run(args)
    except ToolError as exc:
        print(f"disasm: error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"disasm: error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())