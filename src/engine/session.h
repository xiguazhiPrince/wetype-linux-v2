#ifndef WETYPE_ENGINE_SESSION_H
#define WETYPE_ENGINE_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "macho/macho.h"

/*
 * wxime_create_session(config) 的配置结构体，**0x138 字节**。
 *
 * 布局来自官方唯一调用点 0x1002b02ab：
 *   lea -0x1b8(%rbp),%rdi
 *   call _wxime_create_session
 * 即结构体基址 rbp-0x1b8，尺寸由调用点 0x1002b0438 的
 *   mov $0x138,%edx ; memcpy
 * 和 0x1008f4c40 内部把 0x27 个 qword（0x138 字节）整体复制给会话构造函数
 * 共同确认。注意它 **不是** wxime_initialize 的 0xd0 配置：字段语义不同
 * （例如 initialize 的 engine_path 在 0x18，这里 0x18 是 ExtraOption 的一部分）。
 *
 * 字段名只采用能被官方日志字符串或反汇编证实的：
 *   +0x000 async        日志 ", async: "
 *   +0x004 type         日志 "type: "
 *   +0x008 ExtraOption  日志 ", augment option: "（0x24 字节，按值传给
 *                       0x1008eb100 做格式化；+0x020 是其内部的 sp）
 *   +0x040 correction   日志 ",correction: "
 *   +0x041 input        日志 "input: "
 *   +0x042 most_likely  日志 ",most likely: "
 *   +0x043 book_video   日志 ",book_video: "
 *   +0x046 rewrite      日志 ",rewrite: "
 *   +0x068 book_video_feature_flag  日志 ",book_video_feature_flag: "
 *   +0x0b0 is_wifi      日志 ", is_wifi: "
 *   +0x0b8 s2t          日志 ", s2t: "
 * 其余位置在官方构造点只写入 0/1 的布尔，或由运行时环境决定；宿主无法
 * 复现腾讯后端的实验开关，按 0 处理（不臆测语义，保留偏移命名）。
 */
typedef struct {
    uint8_t async;                  /* 0x000 */
    uint8_t flag_01;                /* 0x001 官方构造点写 1 */
    uint8_t reserved_002[2];
    int32_t type;                   /* 0x004 官方正常路径为 0（临时写过 5） */
    uint8_t extra_option[0x24];     /* 0x008 ExtraOption，0x008..0x02b */
    uint8_t reserved_02c[0x14];     /* 0x02c..0x03f */
    uint8_t correction;             /* 0x040 */
    uint8_t input;                  /* 0x041 */
    uint8_t most_likely;            /* 0x042 */
    uint8_t book_video;             /* 0x043 */
    uint8_t reserved_044[2];
    uint8_t rewrite;                /* 0x046 */
    uint8_t reserved_047[0x21];     /* 0x047..0x067 */
    int32_t book_video_feature_flag;/* 0x068 */
    uint8_t reserved_06c[0x44];     /* 0x06c..0x0af */
    uint8_t is_wifi;                /* 0x0b0 */
    uint8_t reserved_0b1[7];
    int32_t s2t;                    /* 0x0b8 */
    uint8_t reserved_0bc[0x2c];     /* 0x0bc..0x0e7 */
    void *flag_callback;            /* 0x0e8 官方写 0x1002a6950（实验开关） */
    uint8_t reserved_0f0[0x38];     /* 0x0f0..0x127 */
    uint8_t flag_128;               /* 0x128 官方构造点写 1 */
    uint8_t reserved_129[0x0f];     /* 0x129..0x137 */
    uint8_t tail[2048 - 0x138];     /* 官方 create_session 传 2048 字节 */
} wsession_config;

_Static_assert(sizeof(wsession_config) == 2048,
               "wxime_create_session config must be 2048 bytes");

/*
 * 官方 mac-capi 把 40 字节 GroupSyncInfo 嵌进 session config +0xf8。
 * 我们之前从未写它，字段全 0（unknown=false → 引擎认为“已加入群组 0”），
 * hint updater 的异常很可能就来自这里。
 */
typedef struct {
    uint8_t unknown;     /* 官方首场景 true */
    uint8_t debug;       /* false */
    uint8_t padding[6];
    uint64_t group_id;             /* +0x08 */
    uint64_t functions;            /* +0x10 */
    uint64_t phrase_version;       /* +0x18 */
    uint64_t dictionary_version;   /* +0x20 */
} wsession_group_sync;

_Static_assert(sizeof(wsession_group_sync) == 40,
               "GroupSyncInfo must be 40 bytes");
_Static_assert(offsetof(wsession_config, async) == 0x000, "async @ 0x000");
_Static_assert(offsetof(wsession_config, flag_01) == 0x001, "flag_01 @ 0x001");
_Static_assert(offsetof(wsession_config, type) == 0x004, "type @ 0x004");
_Static_assert(offsetof(wsession_config, extra_option) == 0x008,
               "extra_option @ 0x008");
_Static_assert(offsetof(wsession_config, correction) == 0x040,
               "correction @ 0x040");
_Static_assert(offsetof(wsession_config, input) == 0x041, "input @ 0x041");
_Static_assert(offsetof(wsession_config, most_likely) == 0x042,
               "most_likely @ 0x042");
_Static_assert(offsetof(wsession_config, book_video) == 0x043,
               "book_video @ 0x043");
_Static_assert(offsetof(wsession_config, rewrite) == 0x046,
               "rewrite @ 0x046");
_Static_assert(offsetof(wsession_config, book_video_feature_flag) == 0x068,
               "book_video_feature_flag @ 0x068");
_Static_assert(offsetof(wsession_config, is_wifi) == 0x0b0,
               "is_wifi @ 0x0b0");
_Static_assert(offsetof(wsession_config, s2t) == 0x0b8, "s2t @ 0x0b8");
_Static_assert(offsetof(wsession_config, flag_callback) == 0x0e8,
               "flag_callback @ 0x0e8");
_Static_assert(offsetof(wsession_config, flag_128) == 0x128,
               "flag_128 @ 0x128");

/*
 * S11：模糊音开关在会话 config 的 +0x0d..+0x1f，位于 +0x08 起的
 * ExtraOption（0x24 字节）内部。依据是官方二进制里 ExtraOption 的字段
 * 顺序（等同日志里 ", augment option: " 打印的那份结构）：
 *   enable_shift_key_correction、enable_exchange、enable_keyboard_neighbour、
 *   enable_insert_at_middle、enable_skip 五个开关之后，
 *   紧跟 19 个 enable_* 模糊音开关（nl、rl、hf、gk、ang、iang、uang、
 *   c_ch、s_sh、z_zh、hui_fei、eng、ing、ong、huang_wang、un_ong、
 *   un_iong、an_ai、eng_ong）。ExtraOption 从 +0x08 开始，前 5 个开关占
 *   +0x08..+0x0c，因此模糊音正好落在 +0x0d..+0x1f。
 * 本阶段只开放其中 9 个，其余位保持 0（见 host/config.c 的映射表）。
 */
#define WSESSION_FUZZY_OFFSET 0x0d

_Static_assert(offsetof(wsession_config, extra_option) + 5
                   == WSESSION_FUZZY_OFFSET,
               "fuzzy switches start at config +0x0d");
_Static_assert(WSESSION_FUZZY_OFFSET + 18 == 0x1f,
               "fuzzy switches end at config +0x1f");

/* 19 个模糊音开关的顺序，对应 +0x0d..+0x1f。 */
typedef enum {
    WSESSION_FUZZY_NL = 0,
    WSESSION_FUZZY_RL,
    WSESSION_FUZZY_HF,
    WSESSION_FUZZY_GK,
    WSESSION_FUZZY_AN_ANG,
    WSESSION_FUZZY_IAN_IANG,
    WSESSION_FUZZY_UAN_UANG,
    WSESSION_FUZZY_C_CH,
    WSESSION_FUZZY_S_SH,
    WSESSION_FUZZY_Z_ZH,
    WSESSION_FUZZY_HUI_FEI,
    WSESSION_FUZZY_EN_ENG,
    WSESSION_FUZZY_IN_ING,
    WSESSION_FUZZY_ON_ONG,
    WSESSION_FUZZY_HUANG_WANG,
    WSESSION_FUZZY_UN_ONG,
    WSESSION_FUZZY_UN_IONG,
    WSESSION_FUZZY_AN_AI,
    WSESSION_FUZZY_ENG_ONG,
    WSESSION_FUZZY_COUNT
} wsession_fuzzy;

/* 写/读会话 config 的模糊音开关（越界参数返回 false，不写内存）。 */
bool wsession_config_set_fuzzy(wsession_config *config, wsession_fuzzy option,
                               bool enabled);
bool wsession_config_get_fuzzy(const wsession_config *config,
                               wsession_fuzzy option);

/*
 * 填宿主可证实的默认值：全零 + flag_01=1、flag_128=1（官方构造点常量）。
 * type/async/实验开关全部为 0。
 */
void wsession_config_init(wsession_config *config);

/*
 * 会话事件监听器（官方 WeTypeX 签名）：
 *   listener(session, types[], payloads[], count, opaque)
 * types[i]==0 候选更新（payload[0]=iterator, payload[2]=cloud iterator），
 * types[i]==2 上屏提交（payload[0]=text, payload[8]=len）。
 */
typedef void (*wsession_listener)(uint64_t session, const int32_t *types,
                                  void *const *payloads, uint32_t count,
                                  void *opaque);

typedef struct {
    uint64_t create;
    uint64_t add_listener;
    uint64_t process_input;
    uint64_t candidate_next;
    uint64_t select_candidate;
    uint64_t delete_iterator;
    uint64_t add_cell_dict;
    uint64_t config_dict;
    uint64_t reset_user_id;
    uint64_t reset_session;
    uint64_t destroy_session;
    uint64_t set_bool_option;
} wsession_api;

/*
 * 从 dyld export trie 解析 7 个官方入口。全部命中返回 WERR_OK；
 * 缺任何一个返回 WERR_INPUT（错误已写日志）。
 */
int wsession_api_resolve(const wmacho *macho, wsession_api *api);

/*
 * 建会话。成功时 out_handle 是官方返回的会话指针（非 NULL 才算成功）。
 * 返回 WERR_OK / WERR_CALL（信号，细节见 wcall_last_fault）/ WERR_RESULT。
 */
int wsession_create(const wmacho *macho, const wsession_api *api,
                    const wsession_config *config, uint64_t *out_handle);

/*
 * 注册会话监听器。官方适配层会把它挂到候选列表/上屏等多个观察点，
 * 事件到达时以 (userdata, a1, a2, a3, a4) 调用 listener。
 */
int wsession_add_listener(const wmacho *macho, const wsession_api *api,
                          uint64_t session, wsession_listener listener,
                          void *userdata);

typedef struct {
    const char *text;      /* UTF-8，不要求 NUL 结尾（长度单独给） */
    int32_t text_len;
    const char *context;   /* 第四个参数，见 docs/06-session.md 的推导 */
    int32_t context_len;   /* 官方调用点固定 0x10 */
    int32_t flags;         /* 官方调用点 = context_len；语义待确认 */
} wsession_input;

/*
 * 喂一次输入。返回官方函数的 32 位返回值（成功写入 *out_ret）。
 */
int wsession_process_input(const wmacho *macho, const wsession_api *api,
                           uint64_t session, const wsession_input *input,
                           int *out_ret);

/* 加载一个引擎词典文件。type 来自 imeData.bundle/index.json 的 type 字段。 */
int wsession_add_cell_dict(const wmacho *macho, const wsession_api *api,
                           const char *path, int32_t type, int *out_ret);

/*
 * wxime_config_dict 的词典描述数组。
 *
 * 官方调用点（0x1002b4f09）传的是一个 0x18 字节的 {数组, 数量, 路径}
 * 包装；ResourceMgr::Impl::ConfigDicts 按 0x18 字节一项遍历：
 *   +0x00 NULL                  → 文件模式
 *   +0x08 const char *path      → 词典文件路径
 *   +0x10 int id                → 词典 id（imeData.bundle/index.json 的 type）
 * 非 NULL 的 +0x00 是 fd 模式，宿主不用。
 *
 * +0x10 是用户词典根目录（ConfigDicts 用它拼 `<root>/v5/...`、
 * `<root>/user_hot_word_db_path.conf` 等路径；传 "{}" 会原样出现在
 * openat 里）。资源对象只有跑过一次 ConfigDicts 才进入 “init” 状态；否则
 * wxime_add_cell_dict 打印 "Resource not init ,invoke config dict first"。
 */
typedef struct {
    uint64_t fd_or_null; /* 0x00 文件模式填 0 */
    const char *path;    /* 0x08 */
    int32_t id;          /* 0x10 index.json 的 type */
    int32_t version;   /* 0x14 index.json 的 dict_type */
} wsession_dict_entry;

_Static_assert(sizeof(wsession_dict_entry) == 0x18,
               "dict config entry must be 0x18 bytes");
_Static_assert(offsetof(wsession_dict_entry, path) == 0x08,
               "dict path @ 0x08");
_Static_assert(offsetof(wsession_dict_entry, id) == 0x10, "dict id @ 0x10");

int wsession_config_dicts(const wmacho *macho, const wsession_api *api,
                          const wsession_dict_entry *entries, size_t count,
                          const char *user_dict_path, int *out_ret);

/*
 * wxime_reset_user_id(const char *uin, int len)：把全局引擎配置里的
 * 用户 id 字符串写成十进制数（内部 stoull）。官方 App 从 NSUserDefaults
 * 取 uin；宿主没有这一层，创建会话前要给一个非空数字，否则 create_session
 * 内部的同步路径会 stoull("") 抛 std::invalid_argument。
 */
int wsession_reset_user_id(const wmacho *macho, const wsession_api *api,
                           const char *uin);

/* 候选迭代器输出（wxime_candidate_next 的第二个参数，0x70 字节）。 */
typedef struct {
    const char *text;      /* 0x00 候选文本指针 */
    int32_t text_len;      /* 0x08 字节长度（不含 NUL） */
    const char *comment;   /* 0x10 备注/提示指针 */
    int32_t comment_len;   /* 0x18 */
    uint32_t reserved_1c;
    uint8_t reserved_20[0x30]; /* 0x20..0x4f */
    uint64_t value_50;     /* 0x50 */
    uint64_t value_58;     /* 0x58 */
    int32_t value_60;      /* 0x60 初始化为 -1 */
    uint32_t value_64;     /* 0x64 */
    int32_t value_68;      /* 0x68 */
    int32_t value_6c;      /* 0x6c 初始化为 -1 */
    uint8_t reserved_70[512 - 0x70]; /* 官方 candidate_next 写 512 字节 */
} wsession_candidate;

_Static_assert(sizeof(wsession_candidate) == 512,
               "candidate record must be 512 bytes");
_Static_assert(offsetof(wsession_candidate, text) == 0x00, "candidate text");
_Static_assert(offsetof(wsession_candidate, text_len) == 0x08,
               "candidate text_len");
_Static_assert(offsetof(wsession_candidate, comment) == 0x10,
               "candidate comment");
_Static_assert(offsetof(wsession_candidate, value_50) == 0x50,
               "candidate value_50");

/*
 * 从迭代器取下一个候选。iterator 是官方 candidate iterator 指针
 * （wxime_candidate_next 的第一个参数，内部取 *(void**)iterator 作为实现）。
 * 有候选返回 1，取完返回 0，调用失败返回 -1。
 */
int wsession_candidate_next(const wmacho *macho, const wsession_api *api,
                            uint64_t iterator, wsession_candidate *out);

int wsession_reset(const wmacho *macho, const wsession_api *api,
                   uint64_t session);
int wsession_destroy(const wmacho *macho, const wsession_api *api,
                     uint64_t session);
int wsession_set_bool_option(const wmacho *macho, const wsession_api *api,
                             uint64_t session, int key, bool value);

/* 选中候选（官方 12 参数形态，后 7 个为空）。 */
int wsession_select(const wmacho *macho, const wsession_api *api,
                    uint64_t session, const char *text, uint32_t text_len,
                    const char *id, uint32_t id_len);

/* 读完事件里的 iterator 必须删除。 */
int wsession_delete_iterator(const wmacho *macho, const wsession_api *api,
                             uint64_t iterator);

/*
 * 把候选结构里的 text/comment 拷贝成宿主字符串。
 * 返回 false 表示指针不可读或长度非法。
 */
bool wsession_candidate_text(const wsession_candidate *candidate, char *out,
                             size_t out_size);
bool wsession_candidate_comment(const wsession_candidate *candidate,
                                char *out, size_t out_size);

#endif /* WETYPE_ENGINE_SESSION_H */
