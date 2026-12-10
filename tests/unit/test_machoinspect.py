"""tools/machoinspect.py 的单元测试。

测试使用自造的极小 Mach-O 固件，不读取官方 App，也不复制任何腾讯文件。
"""

from __future__ import annotations

import contextlib
import io
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import machoinspect as mi  # noqa: E402

CPU_X86_64 = 0x01000007
CPU_ARM64 = 0x0100000C


def _align(value: int, alignment: int = 8) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def _uleb(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def _export_trie(names: tuple[str, ...]) -> bytes:
    """构造一个根节点下挂若干叶子的合法 export trie。"""
    if not names:
        return b"\x00\x00"
    payload = b"\x00" + _uleb(0x1000)
    leaf = _uleb(len(payload)) + payload + b"\x00"
    sizes = [len(leaf)] * len(names)

    offsets = [0] * len(names)
    for _ in range(8):
        entries = sum(
            len(name.encode()) + 1 + len(_uleb(offset))
            for name, offset in zip(names, offsets)
        )
        cursor = 2 + entries
        new_offsets = []
        for size in sizes:
            new_offsets.append(cursor)
            cursor += size
        if new_offsets == offsets:
            break
        offsets = new_offsets

    buf = bytearray(b"\x00" + bytes([len(names)]))
    for name, offset in zip(names, offsets):
        buf += name.encode() + b"\x00" + _uleb(offset)
    assert len(buf) == offsets[0], (len(buf), offsets[0])
    buf += leaf * len(names)
    return bytes(buf)


def _segment_command(
    name: str,
    vmaddr: int,
    vmsize: int,
    fileoff: int,
    filesize: int,
    initprot: int,
    sections: tuple[tuple[str, int], ...] = (),
) -> bytes:
    cmdsize = 72 + 80 * len(sections)
    cmd = bytearray(cmdsize)
    struct.pack_into("<II", cmd, 0, mi.LC_SEGMENT_64, cmdsize)
    cmd[8:24] = name.encode().ljust(16, b"\x00")
    struct.pack_into(
        "<QQQQIIII",
        cmd,
        24,
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        7,
        initprot,
        len(sections),
        0,
    )
    for index, (section_name, section_size) in enumerate(sections):
        pos = 72 + 80 * index
        cmd[pos : pos + 16] = section_name.encode().ljust(16, b"\x00")
        cmd[pos + 16 : pos + 32] = name.encode().ljust(16, b"\x00")
        # addr, size, offset, align, reloff, nreloc, flags, reserved1/2/3
        struct.pack_into(
            "<QQIIIIIIII",
            cmd,
            pos + 32,
            vmaddr + 0x1000,
            section_size,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
        )
    return bytes(cmd)


def _dylib_command(cmd: int, path: str) -> bytes:
    raw = path.encode() + b"\x00"
    cmdsize = _align(24 + len(raw))
    out = bytearray(cmdsize)
    struct.pack_into("<IIIIII", out, 0, cmd, cmdsize, 24, 0, 0, 0)
    out[24 : 24 + len(raw)] = raw
    return bytes(out)


def _symbol_blob(symbols: list[tuple[str, int, int, int]]) -> tuple[bytes, bytes]:
    strtab = bytearray(b"\x00")
    strx: dict[str, int] = {}
    for name, _n_type, _n_sect, _n_value in symbols:
        strx[name] = len(strtab)
        strtab += name.encode() + b"\x00"

    nlists = bytearray()
    for name, n_type, n_sect, n_value in symbols:
        nlists += struct.pack("<IBBHQ", strx[name], n_type, n_sect, 0, n_value)
    return bytes(nlists), bytes(strtab)


def _commands(
    cputype: int,
    symoff: int,
    nsyms: int,
    stroff: int,
    strsize: int,
    trie_off: int,
    trie_size: int,
    filesize: int,
    with_dyld_info: bool,
) -> list[bytes]:
    commands = [
        _segment_command("__PAGEZERO", 0, 0x100000000, 0, 0, 0),
        _segment_command(
            "__TEXT",
            0x100000000,
            0x2000,
            0,
            filesize,
            5,
            (("__mod_init_func", 24),),
        ),
        _segment_command(
            "__DATA",
            0x100002000,
            0x1000,
            0,
            0,
            3,
            (("__thread_vars", 48),),
        ),
        struct.pack("<IIIIII", mi.LC_SYMTAB, 24, symoff, nsyms, stroff, strsize),
    ]
    if with_dyld_info:
        commands.append(
            struct.pack(
                "<IIIIIIIIIIII",
                mi.LC_DYLD_INFO_ONLY,
                48,
                0,
                11,
                0,
                22,
                0,
                33,
                0,
                44,
                trie_off,
                trie_size,
            )
        )
    commands.extend(
        [
            _dylib_command(mi.LC_LOAD_DYLIB, "/usr/lib/libSystem.B.dylib"),
            _dylib_command(mi.LC_LOAD_WEAK_DYLIB, "/usr/lib/libweak.dylib"),
            _dylib_command(
                mi.LC_REEXPORT_DYLIB, "@rpath/Reexport.framework/Reexport"
            ),
            _dylib_command(mi.LC_ID_DYLIB, "@rpath/DoNotCount.dylib"),
        ]
    )
    return commands


def make_thin(
    cputype: int = CPU_X86_64,
    *,
    export_names: tuple[str, ...] = ("_main", "_wxime_alpha", "_wxime_beta"),
    with_dyld_info: bool = True,
) -> bytes:
    symbols = [
        ("_$s7SwiftUI4ViewP", 0x01, 0, 0),
        ("_OBJC_CLASS_$_NSObject", 0x01, 0, 0),
        ("__Z3foov", 0x01, 0, 0),
        ("_CFRelease", 0x01, 0, 0),
        ("_SecTrustEvaluate", 0x01, 0, 0),
        ("_kSecAttrLabel", 0x01, 0, 0),
        ("_plain_c_func", 0x01, 0, 0),
        ("_main", 0x0F, 1, 0x100001000),
        ("_wxime_alpha", 0x0F, 1, 0x100001008),
        ("_wxime_beta", 0x0F, 1, 0x100001010),
        ("_local_helper", 0x0E, 1, 0x100001018),
        ("_debug_symbol", 0x24, 1, 0),
    ]
    nlists, strtab = _symbol_blob(symbols)
    trie = _export_trie(export_names)

    placeholder = _commands(cputype, 0, 0, 0, 0, 0, 0, 0, with_dyld_info)
    header_size = 32 + sum(len(command) for command in placeholder)
    symoff = _align(header_size)
    stroff = symoff + len(nlists)
    trie_off = _align(stroff + len(strtab))
    filesize = trie_off + len(trie)

    commands = _commands(
        cputype,
        symoff,
        len(symbols),
        stroff,
        len(strtab),
        trie_off,
        len(trie),
        filesize,
        with_dyld_info,
    )
    sizeofcmds = sum(len(command) for command in commands)
    assert sizeofcmds == sum(len(command) for command in placeholder)

    subtype = 3 if cputype == CPU_X86_64 else 0
    header = struct.pack(
        "<IiiIIIII",
        mi.MH_MAGIC_64,
        cputype,
        subtype,
        2,
        len(commands),
        sizeofcmds,
        0x00200085,
        0,
    )
    blob = bytearray(header + b"".join(commands))
    blob += b"\x00" * (symoff - len(blob))
    blob += nlists
    blob += strtab
    blob += b"\x00" * (trie_off - len(blob))
    blob += trie
    assert len(blob) == filesize
    return bytes(blob)


def make_fat(items: list[tuple[int, bytes]]) -> bytes:
    header_size = 8 + 20 * len(items)
    offsets: list[int] = []
    cursor = _align(header_size)
    for _cputype, data in items:
        offsets.append(cursor)
        cursor = _align(cursor + len(data))

    out = bytearray(cursor)
    struct.pack_into(">II", out, 0, 0xCAFEBABE, len(items))
    for index, (cputype, data) in enumerate(items):
        struct.pack_into(
            ">IIIII",
            out,
            8 + index * 20,
            cputype,
            3 if cputype == CPU_X86_64 else 0,
            offsets[index],
            len(data),
            3,
        )
        out[offsets[index] : offsets[index] + len(data)] = data
    return bytes(out)


def run_cli(argv: list[str]) -> tuple[int, str, str]:
    stdout, stderr = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        code = mi.main(argv)
    return code, stdout.getvalue(), stderr.getvalue()


class MachOInspectTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def write(self, name: str, data: bytes) -> Path:
        path = self.tmp / name
        path.write_bytes(data)
        return path

    # -- 基本解析 ---------------------------------------------------------

    def test_thin_full_report(self) -> None:
        path = self.write("WeType", make_thin())
        report = mi.inspect(str(path))

        self.assertEqual(report["app"], str(path))
        self.assertEqual(report["arch"], "x86_64")
        self.assertEqual(report["base"], "0x100000000")
        self.assertEqual(
            [segment["name"] for segment in report["segments"]],
            ["__PAGEZERO", "__TEXT", "__DATA"],
        )
        segments = {segment["name"]: segment for segment in report["segments"]}
        self.assertEqual(segments["__TEXT"]["vmaddr"], "0x100000000")
        self.assertEqual(segments["__TEXT"]["vmsize"], 0x2000)
        self.assertEqual(segments["__TEXT"]["initprot"], "r-x")
        self.assertEqual(segments["__DATA"]["initprot"], "rw-")
        self.assertEqual(segments["__PAGEZERO"]["initprot"], "---")

        self.assertEqual(
            report["counts"],
            {
                "dylibs": 3,
                "undefined": 7,
                "exports": 3,
                "wxime_exports": 2,
                "inits": 3,
                "tlv": 2,
            },
        )
        self.assertEqual(
            report["imports"],
            {"swift": 1, "c": 1, "cxx": 1, "objc": 1, "cf": 1, "security": 2},
        )
        self.assertEqual(sum(report["imports"].values()), report["counts"]["undefined"])
        self.assertEqual(
            report["dyld_info"],
            {
                "rebase": 11,
                "bind": 22,
                "weak_bind": 33,
                "lazy_bind": 44,
                "export": len(_export_trie(("_main", "_wxime_alpha", "_wxime_beta"))),
            },
        )
        self.assertEqual(report["wxime"], ["wxime_alpha", "wxime_beta"])

    def test_export_trie_drives_exports_and_wxime(self) -> None:
        path = self.write("only-main", make_thin(export_names=("_main",)))
        report = mi.inspect(str(path))
        # 符号表里有 3 个已定义外部符号，但导出 trie 只有 1 个。
        self.assertEqual(report["counts"]["exports"], 1)
        self.assertEqual(report["counts"]["wxime_exports"], 0)
        self.assertEqual(report["wxime"], [])

    def test_symbol_table_fallback_without_dyld_info(self) -> None:
        path = self.write("no-dyld", make_thin(with_dyld_info=False))
        report = mi.inspect(str(path))
        self.assertEqual(report["counts"]["exports"], 3)
        self.assertEqual(report["counts"]["wxime_exports"], 2)
        self.assertEqual(report["dyld_info"]["export"], 0)

    def test_app_directory_resolution(self) -> None:
        bundle = self.tmp / "WeType.app"
        binary = bundle / "Contents" / "MacOS" / "WeType"
        binary.parent.mkdir(parents=True)
        binary.write_bytes(make_thin())

        report = mi.inspect(str(bundle))
        self.assertEqual(report["app"], str(bundle))
        self.assertEqual(report["arch"], "x86_64")

    def test_directory_without_binary_raises(self) -> None:
        bundle = self.tmp / "Empty.app"
        bundle.mkdir()
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(bundle))

    # -- fat 选择 ---------------------------------------------------------

    def test_fat_defaults_to_x86_64_not_first_slice(self) -> None:
        arm = make_thin(CPU_ARM64, export_names=("_main",))
        x86 = make_thin(CPU_X86_64)
        path = self.write("fat", make_fat([(CPU_ARM64, arm), (CPU_X86_64, x86)]))

        report = mi.inspect(str(path))
        self.assertEqual(report["arch"], "x86_64")
        self.assertEqual(report["counts"]["exports"], 3)

    def test_fat_arch_selection(self) -> None:
        arm = make_thin(CPU_ARM64, export_names=("_main",))
        x86 = make_thin(CPU_X86_64)
        path = self.write("fat", make_fat([(CPU_ARM64, arm), (CPU_X86_64, x86)]))

        report = mi.inspect(str(path), "arm64")
        self.assertEqual(report["arch"], "arm64")
        self.assertEqual(report["counts"]["exports"], 1)

    def test_fat_missing_x86_64(self) -> None:
        arm = make_thin(CPU_ARM64)
        path = self.write("arm-only", make_fat([(CPU_ARM64, arm)]))
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path))
        self.assertEqual(mi.inspect(str(path), "arm64")["arch"], "arm64")

    def test_thin_arch_mismatch(self) -> None:
        path = self.write("thin-x86", make_thin(CPU_X86_64))
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path), "arm64")

    def test_unknown_arch(self) -> None:
        path = self.write("thin", make_thin())
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path), "riscv64")

    # -- 错误处理 ---------------------------------------------------------

    def test_missing_path(self) -> None:
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(self.tmp / "does-not-exist"))

    def test_not_macho(self) -> None:
        path = self.write("text", b"hello, this is not a Mach-O file")
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path))

    def test_broken_fat_header(self) -> None:
        path = self.write("broken", b"\xca\xfe\xba\xbe\x00\x00\x00\x01")
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path))

    def test_truncated_load_commands(self) -> None:
        header = struct.pack(
            "<IiiIIIII", mi.MH_MAGIC_64, CPU_X86_64, 3, 2, 9, 0, 0, 0
        )
        path = self.write("truncated", header)
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path))

    def test_32bit_macho_rejected(self) -> None:
        path = self.write("m32", struct.pack("<I", mi.MH_MAGIC_32) + b"\x00" * 28)
        with self.assertRaises(mi.MachOError):
            mi.inspect(str(path))

    # -- 分类函数 ---------------------------------------------------------

    def test_classify_undefined_prefixes(self) -> None:
        cases = {
            "_$s7SwiftUI": "swift",
            "_OBJC_CLASS_$_NSObject": "objc",
            "__Z3foov": "cxx",
            "_CFRelease": "cf",
            "_SecTrustEvaluate": "security",
            "_kSecAttrLabel": "security",
            "_printf": "c",
        }
        for name, expected in cases.items():
            with self.subTest(name=name):
                self.assertEqual(mi.classify_undefined(name), expected)

    # -- CLI --------------------------------------------------------------

    def test_cli_json_contract(self) -> None:
        path = self.write("WeType", make_thin())
        code, stdout, stderr = run_cli(
            ["inspect", "--app", str(path), "--json"]
        )
        self.assertEqual(code, 0)
        self.assertEqual(stderr, "")
        report = json.loads(stdout)
        self.assertEqual(
            list(report),
            [
                "app",
                "arch",
                "base",
                "segments",
                "counts",
                "imports",
                "dyld_info",
                "wxime",
            ],
        )
        self.assertEqual(report["counts"]["dylibs"], 3)
        self.assertEqual(report["app"], str(path))

    def test_cli_human_output(self) -> None:
        path = self.write("WeType", make_thin())
        code, stdout, stderr = run_cli(["inspect", "--app", str(path)])
        self.assertEqual(code, 0)
        self.assertEqual(stderr, "")
        self.assertIn("segments:", stdout)
        self.assertIn("counts: dylibs=3", stdout)
        self.assertIn("wxime_alpha", stdout)

    def test_cli_error_is_exit_3_without_traceback(self) -> None:
        code, stdout, stderr = run_cli(
            ["inspect", "--app", str(self.tmp / "nope"), "--json"]
        )
        self.assertEqual(code, 3)
        self.assertEqual(stdout, "")
        self.assertIn("machoinspect: error:", stderr)
        self.assertNotIn("Traceback", stderr)

    def test_cli_help_exits_zero(self) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(SystemExit) as context:
                mi.main(["--help"])
        self.assertEqual(context.exception.code, 0)


if __name__ == "__main__":
    unittest.main()
