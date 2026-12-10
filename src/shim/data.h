#ifndef WETYPE_SHIM_DATA_H
#define WETYPE_SHIM_DATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 导入符号的两种语义。函数的“地址”就是可调用入口；数据的“地址”必须
 * 是变量自身的地址（官方机器码会再解引用一次，例如
 *   mov <got>(%rip),%rax ; mov (%rax),%rax  ← ___stack_chk_guard
 * ）。把陷阱桩地址当数据用只会读到桩里的机器码，语义是错的。
 */
typedef enum {
    WSHIM_KIND_FUNCTION = 0,
    WSHIM_KIND_DATA = 1
} wshim_kind;

/*
 * 在 Mach-O 原始符号名（保留前导下划线，例如 "___stack_chk_guard"）上
 * 查宿主垫片。命中返回 true，并把宿主地址写入 **address。
 *
 * 命中数据符号时，address 一定是变量地址；命中函数符号时是函数入口。
 * lookup 只匹配 Mach-O 名字，不匹配去下划线后的名字，避免把
 * "___stack_chk_guard" 和 "__stack_chk_guard" 这类相近名字混在一起。
 */
bool shim_lookup(const char *macho_name, void **address, wshim_kind *kind);

/*
 * 弱绑定（BIND_SPECIAL_DYLIB_WEAK_LOOKUP）找不到 dlsym 目标时的最后兜底。
 *
 * 目前只合成 C++ typeinfo 名字对象（Mach-O 名 "__ZTS<mangled>"）：该对象的
 * 内容就是 <mangled>，供 typeid(T).name() / __cxa_demangle 使用。Linux
 * libc++ 把 std::string 的 typeinfo 名字作为隐藏符号，不导出，而 macOS
 * libc++abi 导出；官方 loguru 在打印 std::string 时会 type_name<std::string>()
 * 并 demangle 它，否则会 strdup(NULL)。
 *
 * 命中返回 true，address 指向一个永久有效的 NUL 结尾字符串。
 */
bool shim_weak_lookup(const char *macho_name, void **address);

/*
 * 宿主栈保护 canary。所有 import ___stack_chk_guard 的槽位都指向这里；
 * 官方函数把读到的值压到栈上，返回前再读同一个变量做比较。
 */
extern uintptr_t wshim_stack_chk_guard;

/* ___stack_chk_fail：打印一行后 abort（不返回）。 */
void wshim_stack_chk_fail(void);

/*
 * __tlv_bootstrap：Mach-O 线程局部变量（TLV）的惰性解析入口。
 *
 * x86_64 Darwin 的 TLV 访问序列是
 *   lea  descriptor(%rip),%rdi
 *   call *(%rdi)                 ; descriptor->thunk
 *   ... 结果 = 当前线程的变量地址
 * 没跑过 dyld 的 TLV 初始化时，descriptor->thunk 会被绑定成这个符号。
 * 宿主是单线程 CLI，按 descriptor 分配一块永久零初始化存储并返回
 * block + descriptor->offset 即可；同一 descriptor 重复调用返回同一地址。
 */
void *wshim_tlv_bootstrap(void *descriptor);

/*
 * __tlv_atexit：注册线程局部对象的析构函数。宿主是单次 CLI，退出走
 * `fflush(NULL); _exit()`（不执行 atexit），因此这里只记录并返回 0。
 * 不能在退出时真的回调：回调函数体在映像里，而 prepared_free 已经
 * munmap 映像，与 S05 跳过映像 atexit 是同一个原因。
 */
int wshim_tlv_atexit(void *dtor, void *object, uint64_t key);

/*
 * ___error：Darwin 的 errno 访问器（返回当前线程的 int*）。
 * 宿主直接返回 glibc 的 &errno；errno 是线程局部量，语义一致。
 */
int *wshim_error(void);

/*
 * mmap：Darwin 与 Linux 的常量不同，不能直接把 Darwin 的 flags 交给
 * glibc。实测 tcmalloc 用 `MAP_PRIVATE|MAP_ANON` 申请内存时，Darwin 的
 * MAP_ANON(0x1000) 在 Linux 上是 MAP_EXECUTABLE（无 MAP_ANONYMOUS），
 * 内核按文件映射处理 fd=-1，返回 EBADF，tcmalloc 直接 abort。
 *
 * 这里只翻译已知位：SHARED/PRIVATE/FIXED 同值直传；Darwin MAP_ANON
 * (0x1000) → Linux MAP_ANONYMOUS(0x20)；其余 Darwin 专有位丢弃。
 */
void *wshim_mmap(void *addr, size_t length, int prot, int flags, int fd,
                 int64_t offset);

/*
 * Darwin 的 pthread 静态初始化器带签名常量：
 *   PTHREAD_MUTEX_INITIALIZER  { 0x32AAABA7, 0... }
 *   PTHREAD_COND_INITIALIZER   { 0x3CB0B1BB, 0... }
 * Linux glibc 的对应对象全零表示“已初始化”。直接拿 Darwin 的字节去
 * pthread_mutex_lock，glibc 会把签名当成“已被锁住”，表现为永久 futex
 * 等待（S06 实测 ResourceMgr 构造时死锁）。这一组包装在首次使用时把
 * 签名清零，再调用宿主实现。
 */
int wshim_pthread_mutex_lock(void *mutex);
int wshim_pthread_mutex_trylock(void *mutex);
int wshim_pthread_mutex_unlock(void *mutex);
int wshim_pthread_mutex_destroy(void *mutex);
int wshim_pthread_cond_wait(void *cond, void *mutex);
int wshim_pthread_cond_timedwait(void *cond, void *mutex,
                                 const void *abstime);
int wshim_pthread_cond_signal(void *cond);
int wshim_pthread_cond_broadcast(void *cond);
int wshim_pthread_mutexattr_settype(void *attr, int type);

/* libc++ 的 std::mutex/recursive_mutex 方法同样是导入符号。 */
int wshim_std_mutex_lock(void *mutex);
int wshim_std_mutex_try_lock(void *mutex);
int wshim_std_mutex_unlock(void *mutex);

/*
 * __chkstk_darwin：Darwin 的大栈帧探测函数。编译器在 sub rsp 之前调用
 * 它逐页触碰栈，Linux 的内核会在页错误时自动扩展主线程栈，所以宿主只
 * 需触碰一页并返回。不能直接 ret：调用点之后仍然会写大栈帧，先碰一页
 * 让内核建立栈映射更稳妥。
 */
void wshim_chkstk_darwin(void);

/*
 * stat 系列：Darwin x86_64 的 struct stat 是 144 字节、st_size 在 +0x60；
 * Linux 的 struct stat 是 144 字节但布局完全不同（st_size 在 +0x30）。
 * 引擎用 fstat 取文件大小后直接读 +0x60，宿主必须把 glibc 的结果翻译成
 * Darwin 布局，否则词典 mmap 的 size 会读成 0。
 */
int wshim_stat(const char *path, void *out);
int wshim_lstat(const char *path, void *out);
int wshim_fstat(int fd, void *out);

/*
 * kqueue/kevent：引擎网络层（asio）在 macOS 上用 kqueue。宿主不需要
 * 真正的事件循环，只要让初始化不中断：
 *   - kqueue() 返回一个 eventfd；
 *   - kevent() 对注册请求返回 0，对等待请求用 poll 阻塞（不空转）。
 * 事件永远不会到达，但主流程只建会话、不跑网络，足以通过初始化。
 */
int wshim_kqueue(void);
int wshim_kevent(int kq, const void *changelist, int nchanges,
                 void *eventlist, int nevents, const void *timeout);

/*
 * open：Darwin 与 Linux 的 flags 位不同（O_CREAT/O_TRUNC/O_CLOEXEC/
 * O_DIRECTORY 全不一样），必须翻译。另外引擎的用户词典恢复流程会在
 * 清理目录之后、重建目录之前去打开 `<root>/v5/.user_dict_repair.lock`
 * 和 `<root>/.user_hot_word_repair.lock`；父目录不存在时这里补建。
 */
int wshim_open(const char *path, int flags, ...);

/*
 * fcntl：Darwin 与 Linux 的 F_GETLK/F_SETLK/F_SETLKW 命令号不同
 * （Darwin 7/8/9，Linux 5/6/7），struct flock 布局也不同（Darwin
 * 先 start/len/pid 再 type/whence；Linux 先 type/whence 再 start...）。
 * 用户词典的 SQLite/LevelDB 恢复锁会用到，必须翻译。
 */
int wshim_fcntl(int fd, int cmd, void *arg);

/*
 * 网络拒绝桩。批量跑 __mod_init_func 等于执行 App 的启动代码，里面可能
 * 有 Sentry/遥测/云同步的初始化；宿主不允许任何真实联网，所以
 * socket/connect/getaddrinfo 等入口在解析阶段直接绑到这里的拒绝实现：
 * 返回 -1（或非 0 的 EAI_*）并置 errno=ENETDOWN/ECONNREFUSED，同时按
 * --verbose 记录调用方返回地址，便于事后确认是哪个 ctor 想联网。
 */
int wshim_net_socket(int domain, int type, int protocol);
int wshim_net_connect(int fd, const void *address, unsigned int length);
int wshim_net_bind(int fd, const void *address, unsigned int length);
int wshim_net_listen(int fd, int backlog);
int wshim_net_accept(int fd, void *address, unsigned int *length);
int wshim_net_getaddrinfo(const char *node, const char *service,
                          const void *hints, void **result);
void *wshim_net_gethostbyname(const char *name);
int wshim_net_getnameinfo(const void *address, unsigned int length,
                          char *host, unsigned int host_length, char *service,
                          unsigned int service_length, int flags);
long wshim_net_sendto(int fd, const void *buffer, unsigned long length,
                      int flags, const void *address, unsigned int to_length);
long wshim_net_sendmsg(int fd, const void *message, int flags);
long wshim_net_send(int fd, const void *buffer, unsigned long length,
                    int flags);

/*
 * CoreFoundation 时区：引擎在日志里格式化本地时区名，会走
 * CFTimeZoneCopyDefault → CFTimeZoneGetName → CFStringGetCString。
 * 宿主没有 CoreFoundation，这两个入口返回 NULL；调用点对
 * CFTimeZoneGetName 的返回值有 NULL 检查，会跳过时区名。
 */
void *wshim_cf_timezone_copy_default(void);
void *wshim_cf_timezone_get_name(void *zone);
void wshim_cf_release(void *object);

#endif /* WETYPE_SHIM_DATA_H */
