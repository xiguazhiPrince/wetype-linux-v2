#include "store/store.h"

#include "common/log.h"
#include "macho/macho.h"
#include "store/sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* 路径与目录                                                          */
/* ------------------------------------------------------------------ */

bool wstore_home(char *out, size_t capacity)
{
    const char *explicit_home = getenv("WETYPE_HOME");
    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    int written = -1;

    if (out == NULL || capacity == 0) {
        return false;
    }
    if (explicit_home != NULL && explicit_home[0] != '\0') {
        written = snprintf(out, capacity, "%s", explicit_home);
    } else if (xdg_data != NULL && xdg_data[0] == '/') {
        written = snprintf(out, capacity, "%s/wetype-linux", xdg_data);
    } else if (home != NULL && home[0] == '/') {
        written = snprintf(out, capacity,
                           "%s/.local/share/wetype-linux", home);
    } else {
        written = snprintf(out, capacity, "/tmp/wetype-linux-%u",
                           (unsigned)getuid());
    }
    return written > 0 && (size_t)written < capacity;
}

static int ensure_directory(const char *path)
{
    char buffer[4096];
    char *slash;

    if (path == NULL || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (strlen(path) >= sizeof(buffer)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(buffer, sizeof(buffer), "%s", path);
    for (slash = buffer + 1; *slash != '\0'; slash++) {
        if (*slash == '/') {
            *slash = '\0';
            if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
                return -1;
            }
            *slash = '/';
        }
    }
    if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* JSON 最小实现：写                                                 */
/* ------------------------------------------------------------------ */

static void write_json_string(FILE *stream, const char *value)
{
    const unsigned char *p = (const unsigned char *)value;

    fputc('"', stream);
    for (; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            fputs("\\\"", stream);
            break;
        case '\\':
            fputs("\\\\", stream);
            break;
        case '\b':
            fputs("\\b", stream);
            break;
        case '\f':
            fputs("\\f", stream);
            break;
        case '\n':
            fputs("\\n", stream);
            break;
        case '\r':
            fputs("\\r", stream);
            break;
        case '\t':
            fputs("\\t", stream);
            break;
        default:
            if (*p < 0x20) {
                fprintf(stream, "\\u%04x", (unsigned)*p);
            } else {
                fputc((int)*p, stream);
            }
            break;
        }
    }
    fputc('"', stream);
}

/* ------------------------------------------------------------------ */
/* JSON 最小实现：读（扁平对象，值只支持字符串与整数）                  */
/* ------------------------------------------------------------------ */

typedef enum {
    WSTORE_FIELD_STRING,
    WSTORE_FIELD_NUMBER
} wstore_field_kind;

typedef struct {
    const char *key;
    wstore_field_kind kind;
    char *string_out;
    size_t string_capacity;
    size_t string_length;
    long long number_out;
    bool seen;
} wstore_field;

static void skip_ws(const char **cursor)
{
    while (**cursor == ' ' || **cursor == '\t' || **cursor == '\r'
           || **cursor == '\n') {
        (*cursor)++;
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/*
 * 输出容量按「最多 capacity-1 字节 + NUL」处理。out 为 NULL 时只计数，
 * 用于跳过不关心的字段。
 */
static bool append_byte(char *out, size_t capacity, size_t *used,
                        unsigned char byte)
{
    if (out != NULL) {
        if (*used + 1 >= capacity) {
            return false;
        }
        out[*used] = (char)byte;
    }
    (*used)++;
    return true;
}

static bool append_utf8(char *out, size_t capacity, size_t *used,
                        unsigned code)
{
    if (code < 0x80) {
        return append_byte(out, capacity, used, (unsigned char)code);
    }
    if (code < 0x800) {
        return append_byte(out, capacity, used, (unsigned char)(0xc0 | (code >> 6)))
               && append_byte(out, capacity, used,
                              (unsigned char)(0x80 | (code & 0x3f)));
    }
    if (code < 0x10000) {
        return append_byte(out, capacity, used,
                           (unsigned char)(0xe0 | (code >> 12)))
               && append_byte(out, capacity, used,
                              (unsigned char)(0x80 | ((code >> 6) & 0x3f)))
               && append_byte(out, capacity, used,
                              (unsigned char)(0x80 | (code & 0x3f)));
    }
    return append_byte(out, capacity, used,
                       (unsigned char)(0xf0 | (code >> 18)))
           && append_byte(out, capacity, used,
                          (unsigned char)(0x80 | ((code >> 12) & 0x3f)))
           && append_byte(out, capacity, used,
                          (unsigned char)(0x80 | ((code >> 6) & 0x3f)))
           && append_byte(out, capacity, used,
                          (unsigned char)(0x80 | (code & 0x3f)));
}

static bool scan_string(const char **cursor, char *out, size_t capacity,
                        size_t *out_length)
{
    const char *p = *cursor;
    size_t used = 0;

    if (*p != '"') {
        return false;
    }
    p++;
    while (*p != '\0' && *p != '"') {
        unsigned char value = (unsigned char)*p;

        if (value == '\\') {
            p++;
            if (*p == 'u') {
                unsigned code = 0;
                int i;

                p++;
                for (i = 0; i < 4; i++) {
                    int digit;

                    if (p[i] == '\0') {
                        return false;
                    }
                    digit = hex_value(p[i]);
                    if (digit < 0) {
                        return false;
                    }
                    code = code * 16u + (unsigned)digit;
                }
                p += 4;
                if (code >= 0xd800 && code <= 0xdbff && p[0] == '\\'
                    && p[1] == 'u') {
                    unsigned low = 0;
                    bool valid = true;

                    for (i = 0; i < 4; i++) {
                        int digit;

                        if (p[2 + i] == '\0') {
                            valid = false;
                            break;
                        }
                        digit = hex_value(p[2 + i]);
                        if (digit < 0) {
                            valid = false;
                            break;
                        }
                        low = low * 16u + (unsigned)digit;
                    }
                    if (valid && low >= 0xdc00 && low <= 0xdfff) {
                        code = 0x10000u + ((code - 0xd800u) << 10)
                               + (low - 0xdc00u);
                        p += 6;
                    }
                }
                if (!append_utf8(out, capacity, &used, code)) {
                    return false;
                }
                continue;
            }
            switch (*p) {
            case '"':
                value = '"';
                break;
            case '\\':
                value = '\\';
                break;
            case '/':
                value = '/';
                break;
            case 'b':
                value = '\b';
                break;
            case 'f':
                value = '\f';
                break;
            case 'n':
                value = '\n';
                break;
            case 'r':
                value = '\r';
                break;
            case 't':
                value = '\t';
                break;
            default:
                return false;
            }
            p++;
        } else {
            p++;
        }
        if (!append_byte(out, capacity, &used, value)) {
            return false;
        }
    }
    if (*p != '"') {
        return false;
    }
    p++;
    if (out != NULL) {
        out[used] = '\0';
    }
    if (out_length != NULL) {
        *out_length = used;
    }
    *cursor = p;
    return true;
}

static bool scan_number(const char **cursor, long long *out)
{
    char *end = NULL;
    long long value = strtoll(*cursor, &end, 10);

    if (end == *cursor) {
        return false;
    }
    *cursor = end;
    *out = value;
    return true;
}

static bool parse_flat_object(const char *line, wstore_field *fields,
                              size_t field_count)
{
    const char *p = line;

    skip_ws(&p);
    if (*p != '{') {
        return false;
    }
    p++;
    for (;;) {
        char key[32];
        size_t key_length = 0;
        size_t i;
        wstore_field *field = NULL;

        skip_ws(&p);
        if (*p == '}') {
            p++;
            break;
        }
        if (!scan_string(&p, key, sizeof(key), &key_length)) {
            return false;
        }
        skip_ws(&p);
        if (*p != ':') {
            return false;
        }
        p++;
        skip_ws(&p);
        for (i = 0; i < field_count; i++) {
            if (strcmp(fields[i].key, key) == 0) {
                field = &fields[i];
                break;
            }
        }
        if (*p == '"') {
            size_t length = 0;

            if (field != NULL && field->kind == WSTORE_FIELD_STRING) {
                if (!scan_string(&p, field->string_out,
                                 field->string_capacity, &length)) {
                    return false;
                }
                field->string_length = length;
                field->seen = true;
            } else if (!scan_string(&p, NULL, 0, &length)) {
                return false;
            }
        } else {
            long long number = 0;

            if (!scan_number(&p, &number)) {
                return false;
            }
            if (field != NULL) {
                if (field->kind != WSTORE_FIELD_NUMBER) {
                    return false;
                }
                field->number_out = number;
                field->seen = true;
            }
        }
        skip_ws(&p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            p++;
            break;
        }
        return false;
    }
    skip_ws(&p);
    return *p == '\0';
}

/* ------------------------------------------------------------------ */
/* 校验与哈希                                                          */
/* ------------------------------------------------------------------ */

static bool valid_trigger(const char *trigger)
{
    size_t length;
    size_t i;

    if (trigger == NULL) {
        return false;
    }
    length = strlen(trigger);
    if (length == 0 || length > WSTORE_TRIGGER_MAX) {
        return false;
    }
    for (i = 0; i < length; i++) {
        unsigned char c = (unsigned char)trigger[i];

        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ascii_equal_case(const char *left, const char *right)
{
    while (*left != '\0' && *right != '\0') {
        if (ascii_lower(*left) != ascii_lower(*right)) {
            return false;
        }
        left++;
        right++;
    }
    return *left == '\0' && *right == '\0';
}

void wstore_hash_hex16(const char *text, char out[WSTORE_HASH_HEX + 1])
{
    char full[WSHA256_HEX_SIZE];

    wsha256_hex(text != NULL ? text : "", text != NULL ? strlen(text) : 0,
                full);
    memcpy(out, full, WSTORE_HASH_HEX);
    out[WSTORE_HASH_HEX] = '\0';
}

/* ------------------------------------------------------------------ */
/* 内存表                                                              */
/* ------------------------------------------------------------------ */

static bool ensure_phrase_capacity(wstore *store, size_t wanted)
{
    size_t capacity;
    wstore_phrase *grown;

    if (wanted <= store->phrase_capacity) {
        return true;
    }
    capacity = store->phrase_capacity == 0 ? 16 : store->phrase_capacity;
    while (capacity < wanted) {
        capacity *= 2;
    }
    grown = realloc(store->phrases, capacity * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    store->phrases = grown;
    store->phrase_capacity = capacity;
    return true;
}

static bool ensure_clip_capacity(wstore *store, size_t wanted)
{
    size_t capacity;
    wstore_clip *grown;

    if (wanted <= store->clip_capacity) {
        return true;
    }
    capacity = store->clip_capacity == 0 ? 16 : store->clip_capacity;
    while (capacity < wanted) {
        capacity *= 2;
    }
    grown = realloc(store->clips, capacity * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    store->clips = grown;
    store->clip_capacity = capacity;
    return true;
}

static size_t find_phrase_index(const wstore *store, const char *trigger)
{
    size_t i;

    if (trigger == NULL) {
        return (size_t)-1;
    }
    for (i = 0; i < store->phrase_count; i++) {
        if (ascii_equal_case(store->phrases[i].trigger, trigger)) {
            return i;
        }
    }
    return (size_t)-1;
}

static void remove_phrase_at(wstore *store, size_t index)
{
    wstore_phrase *entry;

    if (index >= store->phrase_count) {
        return;
    }
    entry = &store->phrases[index];
    free(entry->trigger);
    free(entry->text);
    if (index + 1 < store->phrase_count) {
        memmove(entry, entry + 1,
                (store->phrase_count - index - 1) * sizeof(*entry));
    }
    store->phrase_count--;
}

/* ------------------------------------------------------------------ */
/* 原子写                                                              */
/* ------------------------------------------------------------------ */

static int flush_phrases(wstore *store)
{
    char temp[4096 + 32];
    FILE *stream;
    int fd;
    int written;
    size_t i;
    int rc = WERR_OK;

    written = snprintf(temp, sizeof(temp), "%s.tmp.%ld", store->phrases_path,
                       (long)getpid());
    if (written <= 0 || (size_t)written >= sizeof(temp)) {
        wlog_error("phase=store file=phrases detail=\"临时文件路径过长\"");
        return WERR_RESULT;
    }
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        int saved = errno;

        wlog_error("phase=store file=phrases path=\"%s\" errno=%d"
                   " detail=\"%s\"", temp, saved, strerror(saved));
        return WERR_RESULT;
    }
    stream = fdopen(fd, "w");
    if (stream == NULL) {
        int saved = errno;

        wlog_error("phase=store file=phrases path=\"%s\" errno=%d"
                   " detail=\"%s\"", temp, saved, strerror(saved));
        close(fd);
        unlink(temp);
        return WERR_RESULT;
    }
    for (i = 0; i < store->phrase_count; i++) {
        const wstore_phrase *entry = &store->phrases[i];

        fputs("{\"trigger\":", stream);
        write_json_string(stream, entry->trigger);
        fputs(",\"text\":", stream);
        write_json_string(stream, entry->text);
        fprintf(stream, ",\"updated\":%lld}\n", entry->updated);
    }
    if (ferror(stream)) {
        rc = WERR_RESULT;
    }
    if (rc == WERR_OK && fflush(stream) != 0) {
        rc = WERR_RESULT;
    }
    if (rc == WERR_OK) {
        (void)fsync(fileno(stream));
    }
    if (fclose(stream) != 0) {
        rc = WERR_RESULT;
    }
    if (rc == WERR_OK && rename(temp, store->phrases_path) != 0) {
        int saved = errno;

        wlog_error("phase=store file=phrases path=\"%s\" errno=%d"
                   " detail=\"%s\"", store->phrases_path, saved,
                   strerror(saved));
        rc = WERR_RESULT;
    }
    if (rc != WERR_OK) {
        int saved = errno;

        if (saved != 0) {
            wlog_error("phase=store file=phrases path=\"%s\" errno=%d"
                       " detail=\"%s\"", temp, saved, strerror(saved));
        }
        unlink(temp);
    }
    return rc;
}

static int flush_clips(wstore *store)
{
    char temp[4096 + 32];
    FILE *stream;
    int fd;
    int written;
    size_t i;
    int rc = WERR_OK;

    written = snprintf(temp, sizeof(temp), "%s.tmp.%ld", store->clips_path,
                       (long)getpid());
    if (written <= 0 || (size_t)written >= sizeof(temp)) {
        wlog_error("phase=store file=clipboard detail=\"临时文件路径过长\"");
        return WERR_RESULT;
    }
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        int saved = errno;

        wlog_error("phase=store file=clipboard path=\"%s\" errno=%d"
                   " detail=\"%s\"", temp, saved, strerror(saved));
        return WERR_RESULT;
    }
    stream = fdopen(fd, "w");
    if (stream == NULL) {
        int saved = errno;

        wlog_error("phase=store file=clipboard path=\"%s\" errno=%d"
                   " detail=\"%s\"", temp, saved, strerror(saved));
        close(fd);
        unlink(temp);
        return WERR_RESULT;
    }
    for (i = 0; i < store->clip_count; i++) {
        const wstore_clip *entry = &store->clips[i];

        fputs("{\"text\":", stream);
        write_json_string(stream, entry->text);
        fprintf(stream, ",\"updated\":%lld,\"hash\":", entry->updated);
        write_json_string(stream, entry->hash);
        fputs("}\n", stream);
    }
    if (ferror(stream)) {
        rc = WERR_RESULT;
    }
    if (rc == WERR_OK && fflush(stream) != 0) {
        rc = WERR_RESULT;
    }
    if (rc == WERR_OK) {
        (void)fsync(fileno(stream));
    }
    if (fclose(stream) != 0) {
        rc = WERR_RESULT;
    }
    if (rc == WERR_OK && rename(temp, store->clips_path) != 0) {
        int saved = errno;

        wlog_error("phase=store file=clipboard path=\"%s\" errno=%d"
                   " detail=\"%s\"", store->clips_path, saved,
                   strerror(saved));
        rc = WERR_RESULT;
    }
    if (rc != WERR_OK) {
        unlink(temp);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* 加载                                                                */
/* ------------------------------------------------------------------ */

static int load_phrases(wstore *store)
{
    FILE *stream;
    char *line = NULL;
    size_t line_capacity = 0;
    ssize_t length;
    int rc = WERR_OK;

    stream = fopen(store->phrases_path, "r");
    if (stream == NULL) {
        if (errno == ENOENT) {
            return WERR_OK;
        }
        {
            int saved = errno;

            wlog_error("phase=store file=phrases path=\"%s\" errno=%d"
                       " detail=\"%s\"", store->phrases_path, saved,
                       strerror(saved));
        }
        return WERR_RESULT;
    }
    while ((length = getline(&line, &line_capacity, stream)) >= 0) {
        char trigger[WSTORE_TRIGGER_MAX + 1];
        char text[WSTORE_PHRASE_TEXT_MAX + 1];
        wstore_field fields[3];
        size_t index;
        char *trigger_copy;
        char *text_copy;

        while (length > 0 && (line[length - 1] == '\n'
                              || line[length - 1] == '\r')) {
            line[--length] = '\0';
        }
        if (length == 0) {
            continue;
        }
        memset(fields, 0, sizeof(fields));
        fields[0].key = "trigger";
        fields[0].kind = WSTORE_FIELD_STRING;
        fields[0].string_out = trigger;
        fields[0].string_capacity = sizeof(trigger);
        fields[1].key = "text";
        fields[1].kind = WSTORE_FIELD_STRING;
        fields[1].string_out = text;
        fields[1].string_capacity = sizeof(text);
        fields[2].key = "updated";
        fields[2].kind = WSTORE_FIELD_NUMBER;
        if (!parse_flat_object(line, fields, 3) || !fields[0].seen
            || !fields[1].seen) {
            wlog_warn("phase=store file=phrases detail=\"跳过无法解析的行\"");
            continue;
        }
        if (store->phrase_count >= WSTORE_MAX_PHRASES) {
            wlog_warn("phase=store file=phrases detail=\"超过 %d 条，忽略其余"
                      "行\"", WSTORE_MAX_PHRASES);
            break;
        }
        trigger_copy = strdup(trigger);
        text_copy = strdup(text);
        if (trigger_copy == NULL || text_copy == NULL) {
            free(trigger_copy);
            free(text_copy);
            rc = WERR_RESULT;
            break;
        }
        index = find_phrase_index(store, trigger);
        if (index != (size_t)-1) {
            free(store->phrases[index].trigger);
            free(store->phrases[index].text);
            store->phrases[index].trigger = trigger_copy;
            store->phrases[index].text = text_copy;
            store->phrases[index].updated = fields[2].number_out;
            continue;
        }
        if (!ensure_phrase_capacity(store, store->phrase_count + 1)) {
            free(trigger_copy);
            free(text_copy);
            rc = WERR_RESULT;
            break;
        }
        store->phrases[store->phrase_count].trigger = trigger_copy;
        store->phrases[store->phrase_count].text = text_copy;
        store->phrases[store->phrase_count].updated = fields[2].number_out;
        store->phrase_count++;
    }
    if (ferror(stream)) {
        rc = WERR_RESULT;
    }
    free(line);
    fclose(stream);
    return rc;
}

static int load_clips(wstore *store)
{
    FILE *stream;
    char *line = NULL;
    size_t line_capacity = 0;
    char *text = NULL;
    ssize_t length;
    int rc = WERR_OK;

    stream = fopen(store->clips_path, "r");
    if (stream == NULL) {
        if (errno == ENOENT) {
            return WERR_OK;
        }
        {
            int saved = errno;

            wlog_error("phase=store file=clipboard path=\"%s\" errno=%d"
                       " detail=\"%s\"", store->clips_path, saved,
                       strerror(saved));
        }
        return WERR_RESULT;
    }
    text = malloc(WSTORE_CLIP_TEXT_MAX + 1);
    if (text == NULL) {
        fclose(stream);
        return WERR_RESULT;
    }
    while ((length = getline(&line, &line_capacity, stream)) >= 0) {
        wstore_field fields[3];
        char hash[WSTORE_HASH_HEX + 1];
        size_t i;
        bool duplicate = false;
        char *copy;

        while (length > 0 && (line[length - 1] == '\n'
                              || line[length - 1] == '\r')) {
            line[--length] = '\0';
        }
        if (length == 0) {
            continue;
        }
        memset(fields, 0, sizeof(fields));
        fields[0].key = "text";
        fields[0].kind = WSTORE_FIELD_STRING;
        fields[0].string_out = text;
        fields[0].string_capacity = WSTORE_CLIP_TEXT_MAX + 1;
        fields[1].key = "updated";
        fields[1].kind = WSTORE_FIELD_NUMBER;
        fields[2].key = "hash";
        fields[2].kind = WSTORE_FIELD_STRING;
        if (!parse_flat_object(line, fields, 3) || !fields[0].seen) {
            wlog_warn("phase=store file=clipboard detail=\"跳过无法解析的行\"");
            continue;
        }
        if (store->clip_count >= WSTORE_MAX_CLIPS) {
            wlog_warn("phase=store file=clipboard detail=\"超过 %d 条，忽略"
                      "其余行\"", WSTORE_MAX_CLIPS);
            break;
        }
        wstore_hash_hex16(text, hash);
        for (i = 0; i < store->clip_count; i++) {
            if (strcmp(store->clips[i].hash, hash) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        copy = strdup(text);
        if (copy == NULL || !ensure_clip_capacity(store,
                                                  store->clip_count + 1)) {
            free(copy);
            rc = WERR_RESULT;
            break;
        }
        store->clips[store->clip_count].text = copy;
        store->clips[store->clip_count].updated = fields[1].number_out;
        snprintf(store->clips[store->clip_count].hash,
                 sizeof(store->clips[0].hash), "%s", hash);
        store->clip_count++;
    }
    if (ferror(stream)) {
        rc = WERR_RESULT;
    }
    free(text);
    free(line);
    fclose(stream);
    return rc;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

int wstore_open(wstore *store)
{
    int written;
    int rc;

    if (store == NULL) {
        return WERR_RESULT;
    }
    memset(store, 0, sizeof(*store));
    if (!wstore_home(store->home, sizeof(store->home))) {
        wlog_error("phase=store detail=\"无法确定 WETYPE_HOME\"");
        return WERR_RESULT;
    }
    if (ensure_directory(store->home) != 0) {
        int saved = errno;

        wlog_error("phase=store path=\"%s\" errno=%d detail=\"%s\"",
                   store->home, saved, strerror(saved));
        return WERR_RESULT;
    }
    written = snprintf(store->phrases_path, sizeof(store->phrases_path),
                       "%s/phrases.jsonl", store->home);
    if (written <= 0 || (size_t)written >= sizeof(store->phrases_path)) {
        wlog_error("phase=store detail=\"phrases.jsonl 路径过长\"");
        return WERR_RESULT;
    }
    written = snprintf(store->clips_path, sizeof(store->clips_path),
                       "%s/clipboard.jsonl", store->home);
    if (written <= 0 || (size_t)written >= sizeof(store->clips_path)) {
        wlog_error("phase=store detail=\"clipboard.jsonl 路径过长\"");
        return WERR_RESULT;
    }
    rc = load_phrases(store);
    if (rc != WERR_OK) {
        wstore_close(store);
        return rc;
    }
    rc = load_clips(store);
    if (rc != WERR_OK) {
        wstore_close(store);
        return rc;
    }
    return WERR_OK;
}

void wstore_close(wstore *store)
{
    size_t i;

    if (store == NULL) {
        return;
    }
    for (i = 0; i < store->phrase_count; i++) {
        free(store->phrases[i].trigger);
        free(store->phrases[i].text);
    }
    free(store->phrases);
    for (i = 0; i < store->clip_count; i++) {
        free(store->clips[i].text);
    }
    free(store->clips);
    memset(store, 0, sizeof(*store));
}

int wstore_phrase_add(wstore *store, const char *trigger, const char *text)
{
    size_t index;
    char *trigger_copy;
    char *text_copy;
    long long now;

    if (store == NULL || !valid_trigger(trigger) || text == NULL) {
        return WERR_INPUT;
    }
    if (strlen(text) > WSTORE_PHRASE_TEXT_MAX) {
        return WERR_INPUT;
    }
    trigger_copy = strdup(trigger);
    text_copy = strdup(text);
    if (trigger_copy == NULL || text_copy == NULL) {
        free(trigger_copy);
        free(text_copy);
        return WERR_RESULT;
    }
    now = (long long)time(NULL);
    index = find_phrase_index(store, trigger);
    if (index != (size_t)-1) {
        free(store->phrases[index].trigger);
        free(store->phrases[index].text);
        store->phrases[index].trigger = trigger_copy;
        store->phrases[index].text = text_copy;
        store->phrases[index].updated = now;
        return flush_phrases(store);
    }
    if (!ensure_phrase_capacity(store, store->phrase_count + 1)) {
        free(trigger_copy);
        free(text_copy);
        return WERR_RESULT;
    }
    store->phrases[store->phrase_count].trigger = trigger_copy;
    store->phrases[store->phrase_count].text = text_copy;
    store->phrases[store->phrase_count].updated = now;
    store->phrase_count++;
    if (store->phrase_count > WSTORE_MAX_PHRASES) {
        size_t victim = 0;
        size_t i;

        for (i = 1; i < store->phrase_count; i++) {
            if (store->phrases[i].updated
                < store->phrases[victim].updated) {
                victim = i;
            }
        }
        remove_phrase_at(store, victim);
    }
    return flush_phrases(store);
}

int wstore_phrase_remove(wstore *store, const char *trigger, bool *removed)
{
    size_t index;

    if (removed != NULL) {
        *removed = false;
    }
    if (store == NULL || !valid_trigger(trigger)) {
        return WERR_INPUT;
    }
    index = find_phrase_index(store, trigger);
    if (index == (size_t)-1) {
        return WERR_OK;
    }
    remove_phrase_at(store, index);
    if (removed != NULL) {
        *removed = true;
    }
    return flush_phrases(store);
}

const wstore_phrase *wstore_phrase_lookup_case(const wstore *store,
                                               const char *trigger)
{
    size_t index;

    if (store == NULL || trigger == NULL) {
        return NULL;
    }
    index = find_phrase_index(store, trigger);
    if (index == (size_t)-1) {
        return NULL;
    }
    return &store->phrases[index];
}

int wstore_clip_add(wstore *store, const char *text)
{
    char hash[WSTORE_HASH_HEX + 1];
    char *copy;
    long long now;
    size_t i;

    if (store == NULL || text == NULL) {
        return WERR_INPUT;
    }
    if (strlen(text) > WSTORE_CLIP_TEXT_MAX) {
        return WERR_INPUT;
    }
    copy = strdup(text);
    if (copy == NULL) {
        return WERR_RESULT;
    }
    wstore_hash_hex16(text, hash);
    for (i = 0; i < store->clip_count; i++) {
        if (strcmp(store->clips[i].hash, hash) == 0) {
            free(store->clips[i].text);
            if (i + 1 < store->clip_count) {
                memmove(&store->clips[i], &store->clips[i + 1],
                        (store->clip_count - i - 1)
                            * sizeof(store->clips[0]));
            }
            store->clip_count--;
            break;
        }
    }
    if (store->clip_count >= WSTORE_MAX_CLIPS) {
        free(store->clips[store->clip_count - 1].text);
        store->clip_count--;
    }
    if (!ensure_clip_capacity(store, store->clip_count + 1)) {
        free(copy);
        return WERR_RESULT;
    }
    if (store->clip_count > 0) {
        memmove(&store->clips[1], &store->clips[0],
                store->clip_count * sizeof(store->clips[0]));
    }
    now = (long long)time(NULL);
    store->clips[0].text = copy;
    store->clips[0].updated = now;
    snprintf(store->clips[0].hash, sizeof(store->clips[0].hash), "%s", hash);
    store->clip_count++;
    return flush_clips(store);
}

int wstore_clip_clear(wstore *store, size_t *cleared)
{
    size_t i;
    size_t count;

    if (store == NULL) {
        return WERR_INPUT;
    }
    count = store->clip_count;
    for (i = 0; i < store->clip_count; i++) {
        free(store->clips[i].text);
    }
    store->clip_count = 0;
    if (cleared != NULL) {
        *cleared = count;
    }
    return flush_clips(store);
}
