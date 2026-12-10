#!/usr/bin/env python3
"""machoinspect —— 微信输入法 macOS 主程序的 Mach-O 侦察工具。

只读、离线、仅使用 Python 3 标准库。支持 universal（fat）与 thin
64 位小端 Mach-O，默认选择 x86_64 切片，可通过 ``--arch`` 指定。

用法：
    python3 tools/machoinspect.py inspect --app /path/to/WeType.app
    python3 tools/machoinspect.py inspect --app /path/to/WeType --json
    python3 tools/machoinspect.py inspect --app /path/to/WeType --arch arm64

所有可预期的输入错误（路径不存在、不是 Mach-O、fat 头损坏、缺少目标
架构等）统一写入 stderr 并以退出码 3 结束，不输出 Python traceback。
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import sys
from dataclasses import dataclass

EXIT_ERROR = 3

# ---------------------------------------------------------------------------
# 常量
# ---------------------------------------------------------------------------

CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM64 = 0x0100000C

ARCH_CPU_TYPES = {
    "x86_64": CPU_TYPE_X86_64,
    "arm64": CPU_TYPE_ARM64,
}

CPU_NAMES = {
    CPU_TYPE_X86_64: "x86_64",
    CPU_TYPE_ARM64: "arm64",
}

# fat / universal 头。文件里的魔数按大端读取；CIGAM 表示头字段按小端存放。
_FAT_LAYOUTS = {
    0xCAFEBABE: (">", False),
    0xCAFEBABF: (">", True),
    0xBEBAFECA: ("<", False),
    0xBFBAFECA: ("<", True),
}

MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
MH_MAGIC_32 = 0xFEEDFACE
MH_CIGAM_32 = 0xCEFAEDFE

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x02
LC_DYSYMTAB = 0x0B
LC_LOAD_DYLIB = 0x0C
LC_ID_DYLIB = 0x0D
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022
LC_LOAD_WEAK_DYLIB = 0x80000018
LC_REEXPORT_DYLIB = 0x8000001F
LC_DYLD_EXPORTS_TRIE = 0x80000033

N_STAB = 0xE0
N_TYPE = 0x0E
N_UNDF = 0x00
N_EXT = 0x01

SEGMENT_COMMAND_SIZE = 72
SECTION_64_SIZE = 80
N_LIST_64_SIZE = 16

VM_PROT_READ = 0x01
VM_PROT_WRITE = 0x02
VM_PROT_EXECUTE = 0x04

# 导入符号分类。顺序必须与规格一致：swift / objc / cxx / cf / security / c。
_IMPORT_PREFIXES = (
    ("_$s", "swift"),
    ("_OBJC_", "objc"),
    ("__Z", "cxx"),
    ("_CF", "cf"),
    ("_Sec", "security"),
    ("_kSec", "security"),
)

IMPORT_CATEGORIES = ("swift", "c", "cxx", "objc", "cf", "security")


class MachOError(Exception):
    """可预期的输入/解析错误；CLI 捕获后以退出码 3 报告。"""


@dataclass(frozen=True)
class _FatSlice:
    cputype: int
    cpusubtype: int
    offset: int
    size: int
    align: int


# ---------------------------------------------------------------------------
# 基础读取
# ---------------------------------------------------------------------------


class _SliceView:
    """把 fat 里的一个切片包装成「相对切片起点」的只读视图。

    Mach-O 的 load command 里记录的文件偏移（symoff、stroff、segment
    fileoff 等）都以切片起点为基准，而不是整个 fat 文件的起点。
    """

    __slots__ = ("_data", "start", "size")

    def __init__(self, data: bytes, start: int, size: int) -> None:
        self._data = data
        self.start = start
        self.size = size

    def read(self, offset: int, length: int) -> bytes:
        if offset < 0 or length < 0 or offset + length > self.size:
            raise MachOError(
                f"Mach-O 数据被截断：偏移 {offset}、长度 {length} "
                f"超出切片大小 {self.size}"
            )
        begin = self.start + offset
        return self._data[begin : begin + length]

    def u8(self, offset: int) -> int:
        return self.read(offset, 1)[0]

    def u32le(self, offset: int) -> int:
        return struct.unpack("<I", self.read(offset, 4))[0]

    def u64le(self, offset: int) -> int:
        return struct.unpack("<Q", self.read(offset, 8))[0]

    def cstring(self, offset: int, length: int) -> str:
        raw = self.read(offset, length).split(b"\0", 1)[0]
        return raw.decode("utf-8", "replace")


def _read_uleb(buf: bytes, pos: int) -> tuple[int, int]:
    """读取一个 ULEB128，返回 (值, 新位置)。"""
    value = 0
    shift = 0
    while True:
        if pos >= len(buf):
            raise MachOError("export trie 中的 ULEB128 超出边界")
        byte = buf[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, pos
        shift += 7
        if shift > 63:
            raise MachOError("export trie 中的 ULEB128 过大")


def _protection_string(prot: int) -> str:
    """把 VM protection 位转成 rwx 三字符形式（r=读，w=写，x=执行）。"""
    return (
        ("r" if prot & VM_PROT_READ else "-")
        + ("w" if prot & VM_PROT_WRITE else "-")
        + ("x" if prot & VM_PROT_EXECUTE else "-")
    )


def _cpu_name(cputype: int) -> str:
    return CPU_NAMES.get(cputype, f"cpu-0x{cputype:08x}")


# ---------------------------------------------------------------------------
# fat / thin 选择
# ---------------------------------------------------------------------------


def _fat_slices(data: bytes) -> list[_FatSlice] | None:
    """如果是 fat 文件，返回切片表；否则返回 None。"""
    if len(data) < 8:
        return None
    magic = struct.unpack_from(">I", data, 0)[0]
    layout = _FAT_LAYOUTS.get(magic)
    if layout is None:
        return None
    endian, is_64 = layout
    nfat = struct.unpack_from(endian + "I", data, 4)[0]
    if nfat == 0 or nfat > 64:
        raise MachOError(f"fat 头损坏：架构数量 {nfat} 非法")
    entry_size = 32 if is_64 else 20
    expected = 8 + nfat * entry_size
    if len(data) < expected:
        raise MachOError("fat 头损坏：架构表被截断")

    slices: list[_FatSlice] = []
    for index in range(nfat):
        pos = 8 + index * entry_size
        if is_64:
            cputype, cpusubtype, offset, size, align, _reserved = struct.unpack_from(
                endian + "IIQQII", data, pos
            )
        else:
            cputype, cpusubtype, offset, size, align = struct.unpack_from(
                endian + "IIIII", data, pos
            )
        if size <= 0 or offset + size > len(data) or size < 32:
            raise MachOError(f"fat 头损坏：第 {index} 个切片的范围非法")
        slices.append(_FatSlice(cputype, cpusubtype, offset, size, align))
    return slices


def select_slice(data: bytes, arch: str | None = None) -> tuple[int, int, str]:
    """返回 (切片起点, 切片大小, 架构名)。

    fat 默认选 x86_64；thin 直接使用文件本身。``arch`` 可以是
    ``x86_64`` 或 ``arm64``。
    """
    fat = _fat_slices(data)
    if fat is not None:
        if arch is None:
            wanted = CPU_TYPE_X86_64
            matches = [item for item in fat if item.cputype == wanted]
            if not matches:
                raise MachOError(
                    "fat 二进制中没有 x86_64 切片（可用 --arch 指定其他架构）"
                )
            chosen = matches[0]
        else:
            wanted = ARCH_CPU_TYPES.get(arch)
            if wanted is None:
                raise MachOError(
                    f"未知架构 {arch!r}（当前支持：x86_64、arm64）"
                )
            matches = [item for item in fat if item.cputype == wanted]
            if not matches:
                raise MachOError(f"fat 二进制中没有 {arch} 切片")
            chosen = matches[0]
        if struct.unpack_from("<I", data, chosen.offset)[0] != MH_MAGIC_64:
            raise MachOError("fat 切片开头不是 64 位小端 Mach-O")
        return chosen.offset, chosen.size, _cpu_name(chosen.cputype)

    if len(data) < 4:
        raise MachOError("文件太小，不是 Mach-O")
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic in (MH_CIGAM_64, MH_CIGAM_32):
        raise MachOError("暂不支持大端序 Mach-O")
    if magic == MH_MAGIC_32:
        raise MachOError("暂不支持 32 位 Mach-O")
    if magic != MH_MAGIC_64:
        raise MachOError("不是 Mach-O 文件（文件头魔数不匹配）")
    if len(data) < 32:
        raise MachOError("Mach-O 头被截断")

    cputype = struct.unpack_from("<I", data, 4)[0]
    name = _cpu_name(cputype)
    if arch is not None:
        wanted = ARCH_CPU_TYPES.get(arch)
        if wanted is None:
            raise MachOError(f"未知架构 {arch!r}（当前支持：x86_64、arm64）")
        if wanted != cputype:
            raise MachOError(f"thin Mach-O 的架构是 {name}，与 --arch {arch} 不一致")
    return 0, len(data), name


# ---------------------------------------------------------------------------
# load command / 符号 / export trie 解析
# ---------------------------------------------------------------------------


def _parse_segment(view: _SliceView, pos: int, cmdsize: int) -> dict:
    if cmdsize < SEGMENT_COMMAND_SIZE:
        raise MachOError("LC_SEGMENT_64 命令长度非法")
    segname = view.cstring(pos + 8, 16)
    vmaddr = view.u64le(pos + 24)
    vmsize = view.u64le(pos + 32)
    fileoff = view.u64le(pos + 40)
    filesize = view.u64le(pos + 48)
    initprot = view.u32le(pos + 60)
    nsects = view.u32le(pos + 64)
    if SEGMENT_COMMAND_SIZE + nsects * SECTION_64_SIZE > cmdsize:
        raise MachOError(f"段 {segname} 的 section 数量超出命令长度")

    sections: list[dict] = []
    for index in range(nsects):
        sect_pos = pos + SEGMENT_COMMAND_SIZE + index * SECTION_64_SIZE
        sections.append(
            {
                "name": view.cstring(sect_pos, 16),
                "segment": view.cstring(sect_pos + 16, 16),
                "addr": view.u64le(sect_pos + 32),
                "size": view.u64le(sect_pos + 40),
            }
        )

    return {
        "name": segname,
        "vmaddr": vmaddr,
        "vmsize": vmsize,
        "fileoff": fileoff,
        "filesize": filesize,
        "initprot": initprot,
        "sections": sections,
    }


def _parse_symbols(
    view: _SliceView, symtab: dict
) -> tuple[list[str], list[str]]:
    """返回 (未定义符号名, 已定义外部符号名)，均跳过 N_STAB 调试项。"""
    symoff = symtab["symoff"]
    nsyms = symtab["nsyms"]
    stroff = symtab["stroff"]
    strsize = symtab["strsize"]

    if symoff + nsyms * N_LIST_64_SIZE > view.size:
        raise MachOError("LC_SYMTAB 的符号表超出切片范围")
    if stroff + strsize > view.size:
        raise MachOError("LC_SYMTAB 的字符串表超出切片范围")

    strtab = view.read(stroff, strsize)
    undefined: list[str] = []
    defined_external: list[str] = []

    for index in range(nsyms):
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from(
            "<IBBHQ", view.read(symoff + index * N_LIST_64_SIZE, N_LIST_64_SIZE), 0
        )
        if n_type & N_STAB:
            continue
        if n_strx >= len(strtab):
            raise MachOError(f"第 {index} 个符号的名称索引越界")
        end = strtab.find(b"\0", n_strx)
        if end < 0:
            end = len(strtab)
        name = strtab[n_strx:end].decode("utf-8", "replace")

        if (n_type & N_TYPE) == N_UNDF and n_value == 0:
            undefined.append(name)
        elif (n_type & N_TYPE) != 0 and (n_type & N_EXT):
            defined_external.append(name)

    return undefined, defined_external


def _parse_export_trie(view: _SliceView, offset: int, size: int) -> list[str]:
    """遍历 dyld export trie，返回所有叶子（导出符号）名。"""
    if offset < 0 or size <= 0 or offset + size > view.size:
        raise MachOError("export trie 的范围超出切片")
    trie = view.read(offset, size)

    names: list[str] = []
    stack: list[tuple[int, bytes]] = [(0, b"")]
    # 正常 trie 是树；用步数上限防止畸形数据造成死循环。
    budget = 4_000_000

    while stack:
        budget -= 1
        if budget < 0:
            raise MachOError("export trie 节点数量异常（可能存在环）")
        node_offset, prefix = stack.pop()
        if node_offset >= len(trie):
            raise MachOError("export trie 节点偏移越界")

        pos = node_offset
        terminal_size, pos = _read_uleb(trie, pos)
        if terminal_size:
            if pos + terminal_size > len(trie):
                raise MachOError("export trie 的终端数据越界")
            names.append(prefix.decode("utf-8", "replace"))
            pos += terminal_size

        if pos >= len(trie):
            raise MachOError("export trie 缺少子节点计数")
        child_count = trie[pos]
        pos += 1
        for _ in range(child_count):
            nul = trie.find(b"\0", pos)
            if nul < 0:
                raise MachOError("export trie 的边名未以 NUL 结束")
            edge = trie[pos:nul]
            child_offset, pos = _read_uleb(trie, nul + 1)
            stack.append((child_offset, prefix + edge))

    return names


def _collect_load_commands(
    view: _SliceView,
) -> tuple[list[dict], dict | None, dict | None, dict | None, list[str], str | None, tuple[int, int] | None]:
    """解析所有 load command，返回解析结果集合。"""
    magic = view.u32le(0)
    if magic != MH_MAGIC_64:
        raise MachOError("切片不是 64 位小端 Mach-O")

    ncmds = view.u32le(16)
    sizeofcmds = view.u32le(20)
    if sizeofcmds > view.size - 32:
        raise MachOError("Mach-O 头中的 sizeofcmds 超出切片")
    if ncmds > 65535:
        raise MachOError("Mach-O 头中的 ncmds 异常")

    segments: list[dict] = []
    symtab: dict | None = None
    dysymtab: dict | None = None
    dyld_info: dict | None = None
    exports_trie: tuple[int, int] | None = None
    dylibs: list[str] = []
    id_dylib: str | None = None

    pos = 32
    limit = 32 + sizeofcmds
    for index in range(ncmds):
        if pos + 8 > limit:
            raise MachOError(f"第 {index} 个 load command 越过 sizeofcmds 区域")
        cmd = view.u32le(pos)
        cmdsize = view.u32le(pos + 4)
        if cmdsize < 8 or pos + cmdsize > limit:
            raise MachOError(f"第 {index} 个 load command 的 cmdsize 非法")

        if cmd == LC_SEGMENT_64:
            segments.append(_parse_segment(view, pos, cmdsize))
        elif cmd == LC_SYMTAB:
            if cmdsize < 24:
                raise MachOError("LC_SYMTAB 命令长度非法")
            symtab = {
                "symoff": view.u32le(pos + 8),
                "nsyms": view.u32le(pos + 12),
                "stroff": view.u32le(pos + 16),
                "strsize": view.u32le(pos + 20),
            }
        elif cmd == LC_DYSYMTAB:
            if cmdsize < 80:
                raise MachOError("LC_DYSYMTAB 命令长度非法")
            dysymtab = {
                "ilocalsym": view.u32le(pos + 8),
                "nlocalsym": view.u32le(pos + 12),
                "iextdefsym": view.u32le(pos + 16),
                "nextdefsym": view.u32le(pos + 20),
                "iundefsym": view.u32le(pos + 24),
                "nundefsym": view.u32le(pos + 28),
            }
        elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
            if cmdsize < 48:
                raise MachOError("LC_DYLD_INFO_ONLY 命令长度非法")
            dyld_info = {
                "rebase_off": view.u32le(pos + 8),
                "rebase_size": view.u32le(pos + 12),
                "bind_off": view.u32le(pos + 16),
                "bind_size": view.u32le(pos + 20),
                "weak_bind_off": view.u32le(pos + 24),
                "weak_bind_size": view.u32le(pos + 28),
                "lazy_bind_off": view.u32le(pos + 32),
                "lazy_bind_size": view.u32le(pos + 36),
                "export_off": view.u32le(pos + 40),
                "export_size": view.u32le(pos + 44),
            }
        elif cmd == LC_DYLD_EXPORTS_TRIE:
            if cmdsize < 16:
                raise MachOError("LC_DYLD_EXPORTS_TRIE 命令长度非法")
            exports_trie = (view.u32le(pos + 8), view.u32le(pos + 12))
        elif cmd in (
            LC_LOAD_DYLIB,
            LC_LOAD_WEAK_DYLIB,
            LC_REEXPORT_DYLIB,
            LC_ID_DYLIB,
        ):
            if cmdsize < 24:
                raise MachOError("dylib load command 长度非法")
            name_offset = view.u32le(pos + 8)
            if name_offset >= cmdsize:
                raise MachOError("dylib load command 的路径偏移越界")
            path = view.cstring(pos + name_offset, cmdsize - name_offset)
            if cmd == LC_ID_DYLIB:
                id_dylib = path
            else:
                dylibs.append(path)

        pos += cmdsize

    return segments, symtab, dysymtab, dyld_info, dylibs, id_dylib, exports_trie


def _sum_section_size(segments: list[dict], section_name: str) -> int:
    return sum(
        section["size"]
        for segment in segments
        for section in segment["sections"]
        if section["name"] == section_name
    )


def _base_address(segments: list[dict]) -> int:
    for segment in segments:
        if segment["name"] == "__TEXT":
            return segment["vmaddr"]
    for segment in segments:
        if segment["vmaddr"]:
            return segment["vmaddr"]
    return 0


def classify_undefined(name: str) -> str:
    """按规格给未定义符号分类。"""
    for prefix, category in _IMPORT_PREFIXES:
        if name.startswith(prefix):
            return category
    return "c"


def _parse_slice(data: bytes, offset: int, size: int) -> dict:
    view = _SliceView(data, offset, size)
    (
        segments,
        symtab,
        _dysymtab,
        dyld_info,
        dylibs,
        _id_dylib,
        exports_trie,
    ) = _collect_load_commands(view)

    if symtab is None:
        undefined: list[str] = []
        defined_external: list[str] = []
    else:
        undefined, defined_external = _parse_symbols(view, symtab)

    export_names: list[str]
    if dyld_info is not None and dyld_info["export_size"] > 0:
        export_names = _parse_export_trie(
            view, dyld_info["export_off"], dyld_info["export_size"]
        )
    elif exports_trie is not None and exports_trie[1] > 0:
        export_names = _parse_export_trie(view, exports_trie[0], exports_trie[1])
    else:
        # 老式或裁剪过的二进制没有 export trie 时，用符号表近似导出列表。
        export_names = list(defined_external)

    imports = {category: 0 for category in IMPORT_CATEGORIES}
    for name in undefined:
        imports[classify_undefined(name)] += 1

    wxime = sorted(
        {
            name[1:] if name.startswith("_") else name
            for name in export_names
            if name.startswith("_wxime_")
        }
    )

    counts = {
        "dylibs": len(dylibs),
        "undefined": len(undefined),
        "exports": len(export_names),
        "wxime_exports": len(wxime),
        "inits": _sum_section_size(segments, "__mod_init_func") // 8,
        "tlv": _sum_section_size(segments, "__thread_vars") // 24,
    }

    if dyld_info is None:
        dyld_info_out = {
            "rebase": 0,
            "bind": 0,
            "weak_bind": 0,
            "lazy_bind": 0,
            "export": 0,
        }
    else:
        dyld_info_out = {
            "rebase": dyld_info["rebase_size"],
            "bind": dyld_info["bind_size"],
            "weak_bind": dyld_info["weak_bind_size"],
            "lazy_bind": dyld_info["lazy_bind_size"],
            "export": dyld_info["export_size"],
        }

    base = _base_address(segments)
    arch = _cpu_name(view.u32le(4))

    return {
        "arch": arch,
        "base": f"0x{base:x}",
        "segments": [
            {
                "name": segment["name"],
                "vmaddr": f"0x{segment['vmaddr']:x}",
                "vmsize": segment["vmsize"],
                "fileoff": segment["fileoff"],
                "filesize": segment["filesize"],
                "initprot": _protection_string(segment["initprot"]),
            }
            for segment in segments
        ],
        "counts": counts,
        "imports": imports,
        "dyld_info": dyld_info_out,
        "wxime": wxime,
    }


# ---------------------------------------------------------------------------
# 对外接口与 CLI
# ---------------------------------------------------------------------------


def resolve_binary(app: str) -> tuple[str, str]:
    """把 ``--app`` 归一化为 (Mach-O 文件路径, 报告里显示的 app 路径)。"""
    path = os.path.abspath(os.path.expanduser(app))
    if not os.path.exists(path):
        raise MachOError(f"路径不存在: {path}")
    if os.path.isdir(path):
        binary = os.path.join(path, "Contents", "MacOS", "WeType")
        if not os.path.isfile(binary):
            raise MachOError(f"应用包中找不到主程序: {binary}")
        return binary, path
    if not os.path.isfile(path):
        raise MachOError(f"不是普通文件: {path}")
    return path, path


def inspect(app: str, arch: str | None = None) -> dict:
    """解析 .app 或 Mach-O 文件，返回固定契约的 report 字典。"""
    binary, label = resolve_binary(app)
    try:
        with open(binary, "rb") as handle:
            data = handle.read()
    except OSError as exc:
        raise MachOError(f"无法读取 {binary}: {exc}") from exc

    offset, size, _arch_name = select_slice(data, arch)
    report = _parse_slice(data, offset, size)
    return {"app": label, **report}


def format_human(report: dict) -> str:
    """人类可读摘要；字段与 JSON 契约一致，只是换成表格/列表。"""
    lines = [
        f"app:  {report['app']}",
        f"arch: {report['arch']}",
        f"base: {report['base']}",
        "",
        "segments:",
        f"  {'name':<16}{'vmaddr':<16}{'vmsize':>12}{'fileoff':>12}{'filesize':>12}  prot",
    ]
    for segment in report["segments"]:
        lines.append(
            f"  {segment['name']:<16}{segment['vmaddr']:<16}"
            f"{segment['vmsize']:>12}{segment['fileoff']:>12}"
            f"{segment['filesize']:>12}  {segment['initprot']}"
        )

    counts = report["counts"]
    lines.append("")
    lines.append("counts: " + " ".join(f"{key}={value}" for key, value in counts.items()))
    imports = report["imports"]
    lines.append("imports: " + " ".join(f"{key}={value}" for key, value in imports.items()))
    dyld = report["dyld_info"]
    lines.append("dyld_info: " + " ".join(f"{key}={value}" for key, value in dyld.items()))
    lines.append("")
    lines.append(f"wxime exports ({len(report['wxime'])}):")
    if report["wxime"]:
        lines.extend(f"  {name}" for name in report["wxime"])
    else:
        lines.append("  (none)")
    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="machoinspect",
        description="只读侦察 macOS 微信输入法包的 Mach-O 结构（纯 Python 标准库）。",
    )
    subparsers = parser.add_subparsers(
        dest="command", required=True, metavar="<command>"
    )
    inspect_parser = subparsers.add_parser(
        "inspect", help="解析 .app 目录或直接指定的 Mach-O 文件"
    )
    inspect_parser.add_argument(
        "--app",
        required=True,
        metavar="<bundle>",
        help=".app 目录，或直接指向 Mach-O 文件的路径",
    )
    inspect_parser.add_argument(
        "--json", action="store_true", help="输出固定契约的 JSON"
    )
    inspect_parser.add_argument(
        "--arch",
        metavar="<name>",
        help="指定架构（默认 x86_64；当前支持 x86_64、arm64）",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    try:
        if args.command == "inspect":
            report = inspect(args.app, args.arch)
            if args.json:
                print(json.dumps(report, ensure_ascii=False, indent=2))
            else:
                print(format_human(report))
    except MachOError as exc:
        print(f"machoinspect: error: {exc}", file=sys.stderr)
        return EXIT_ERROR
    except OSError as exc:
        print(f"machoinspect: error: {exc}", file=sys.stderr)
        return EXIT_ERROR
    return 0


if __name__ == "__main__":
    sys.exit(main())
