# S03 阶段报告：重定位、符号绑定与陷阱

## 状态

**完成。** `bash tests/accept/S03.sh` 输出 `S03 PASS`；`make check`
（单元测试 + S01 + S02）全绿。未执行 `git commit`，`stage-S02` tag 未动。

## 改动文件

修改：

- `Makefile`：新增 S03 源文件、`-rdynamic -ldl`
- `src/macho/macho.h`：`LC_DYLD_INFO` / `LC_SYMTAB` / dylib 表、未定义符号接口、指令流回调
- `src/macho/loadcmd.c`：解析 `LC_DYLD_INFO(_ONLY)`、`LC_SYMTAB`、四类 dylib 命令
- `src/image/image.h`：rebase / bind 统计与接口
- `cli/main.c`：`bind` 子命令、`--dump-binds`、`--probe`、S03 JSON

新增：

- `src/macho/symtab.c`：未定义外部符号读取与去重
- `src/macho/dyldinfo.c`：rebase / bind / weak_bind / lazy_bind 指令流解码
- `src/image/rebase.c`：rebase 槽位校验（slide=0）
- `src/image/bind.c`：急切绑定、越界校验、绑定明细
- `src/shim/resolver.h`、`src/shim/resolver.c`：符号规范化 + `dlsym(RTLD_DEFAULT)`
- `src/shim/trap.c`：32 字节陷阱桩、RWX/降级分配、`trap_dispatch`（接口在 `resolver.h`）
- `docs/03-bind.md`：格式与语义说明
- `docs/stages/S03-report.md`：本报告

未修改：`tests/accept/**`、`scripts/check.sh`、`tests/accept/ACTIVE`、
`docs/stages/S03.md`。

## 命令与结果

### 构建

```
make wetype
```

无 warning。链接参数含 `-rdynamic` 与 `-ldl`。

### S03 固定验收

```
bash tests/accept/S03.sh
```

```
ok   构建成功
ok   统计不变量通过
ok   符号分类正确
ok   --probe 命中陷阱退出 7
ok   --probe 已解析符号退出 3
ok   未知符号退出 3
S03 PASS
```

### 全量检查

```
make check
```

```
== 单元测试 ==
Ran 20 tests in 0.004s
OK
== 验收 tests/accept/S01.sh ==
S01 PASS
== 验收 tests/accept/S02.sh ==
S02 PASS
check.sh: OK
```

### bind JSON

```
./build/wetype bind --app "$APP" --json
```

```json
{
  "arch": "x86_64",
  "unique_symbols": 4081,
  "binds": 24774,
  "weak_binds": 1840,
  "lazy_binds": 2464,
  "rebases": 197363,
  "resolved": 242,
  "trapped": 3839,
  "all_targets_in_image": true,
  "write_outside_image": 0
}
```

### dump-binds

```
./build/wetype bind --app "$APP" --dump-binds /tmp/s03-binds.json
```

- 文件 3,416,011 字节，29070 行
- 类型分布：`bind=24766`、`weak=1840`、`lazy=2464`
- `_malloc`：`kind=lazy, lib=29, target=0x...`（真实地址）
- `_dispatch_async`：`kind=lazy, lib=29, target="trap"`

### probe

```
./build/wetype bind --app "$APP" --probe _dispatch_async
```

stderr：

```
TRAP symbol=_dispatch_async lib=29 dylib="/usr/lib/libSystem.B.dylib" index=3780 caller=0x...
```

退出码 7。

```
./build/wetype bind --app "$APP" --probe _malloc
```

退出码 3，stderr 为 `PROBE symbol=_malloc status=resolved target=0x...`。

```
./build/wetype bind --app "$APP" --probe _wetype_no_such_symbol
```

退出码 3，`status=unknown`。

### 错误路径

| 命令 | 退出码 |
|---|---|
| `bind --app /nonexistent` | 3 |
| `bind --app "$APP" --arch mips64` | 4 |
| `bind`（缺 `--app`） | 2 |
| `bind --app "$APP" --dump-binds /nonexistent-dir/x` | 3 |
| `wetype nope` | 2 |

### 未定义行为检查

用 UBSAN 构建（`-fsanitize=undefined -fno-sanitize-recover=all`）跑完整
`bind`：退出码 0，无诊断输出。统计仍满足
`resolved + trapped == 4081`（UBSAN 运行时多加载了 libubsan，命中数变为
365，不变量不变）。

ASAN 构建无法运行：映像固定映射在 `0x100000000`，ASAN 已占用该地址，
`MAP_FIXED_NOREPLACE` 返回 `EEXIST`，退出 5。这是工具限制，不是 S03
代码路径问题。

## 已知问题

1. **8 个墓碑槽位。** `bind` 流末尾附近有 8 个 Swift/CoreGraphics 导入
   槽位，段偏移编码为 `-64`，指向 `__DATA_CONST` 之前 64 字节的 `__TEXT`
   尾部（只读）。实现把这类“在映像内、但段不可写”的槽位跳过，verbose 记为
   `skipped_slots=8`，不计入 `write_outside_image`，也不写入
   `--dump-binds`。若严格按“越界即退出 6”处理，本次验收无法通过；实际
   写入该地址会 SIGSEGV。此决定已写入 `docs/03-bind.md` §7，需要 lead 知悉。
2. **解析结果依赖宿主已加载的库。** 正常构建命中 242 个；链接 UBSAN 运行
   时命中 365 个。验收只要求 resolved 与 trapped 之和等于 4081，因此稳定；
   但不要把 242 当作固定值硬编码。
3. **ABI 兼容性未验证。** S03 只把符号解析成地址，`_malloc`、`_free` 等
   与 glibc 同名同 ABI 的符号可以用；C++/Swift/ObjC 符号大多进陷阱。
   S04 真正调用前仍需逐个确认调用约定与语义，不能因为 `resolved` 非零就
   假定可调用。
4. **weak_bind 全部写 0。** 本映像 1840 个 weak 槽位对应的 Darwin 弱定义
   （C++ guard 变量等）在 Linux 都不存在，按规格写 0。若 S04 的静态构造
   依赖这些 guard，需要另行处理。
5. **RWX 降级路径已用预加载库验证，但未在真实 W^X 内核上跑过。** 当前
   内核允许 RWX，正常走单次 mmap；用一个让首次 RWX mmap 返回 `EPERM` 的
   `LD_PRELOAD` 库验证了 `RW → 写桩 → mprotect(R|X)` 分支，bind 与
   probe 都正常。
6. **`--probe` 只按未定义符号表精确匹配。** 不在表中的名字即使宿主
   `dlsym` 能解析，也返回 3；这是规格“未知符号退出 3”的取舍。
7. **rebase 的位 63 标记。** 本映像 308 个 rebase 指针最高位为 1，掩掉后
   指向 `__TEXT`。实现按标记位处理后校验；没有调查该标记的正式名称，只在
   文档中描述为 ld64 标记位。

## 风险

- 墓碑槽位的处理是对官方二进制的兼容性假设；换版本后如果出现更多类似
  负偏移，需要重新核对 dyld 语义，而不是简单放宽越界检查。
- 陷阱桩依赖可执行匿名映射。若目标内核强制 W^X 且 `mprotect` 也受限，
  绑定阶段会以 6 失败；这是安全策略与可执行性的取舍。
- 本阶段不初始化引擎、不调用真实函数。任何“resolved 就可以调”的假设都
  应留到 S04 用真实调用验证。
