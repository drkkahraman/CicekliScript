#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "debug.h"
#include "eval.h"
#include "parser.h"
#include "gc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <ctype.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define MAX_FRAMES 256

typedef struct {
    bool active;
    bool is_dap;
    bool stop_on_entry;
    bool has_stopped_entry;
    DebugStepMode step_mode;
    int step_depth;
    int last_stop_line;
    const char* current_file;
    char* source_code;
    char** source_lines;
    size_t line_count;
    Breakpoint* breakpoints;
    int next_bp_id;
    CallFrame stack[MAX_FRAMES];
    int stack_depth;
    int dap_seq;
} DebuggerState;

static DebuggerState dbg = {
    .active = false,
    .is_dap = false,
    .stop_on_entry = false,
    .has_stopped_entry = false,
    .step_mode = DEBUG_MODE_CONTINUE,
    .step_depth = 0,
    .last_stop_line = -1,
    .current_file = "main.ccl",
    .source_code = NULL,
    .source_lines = NULL,
    .line_count = 0,
    .breakpoints = NULL,
    .next_bp_id = 1,
    .stack_depth = 0,
    .dap_seq = 1
};

void debugger_init(bool dap_mode) {
    dbg.active = true;
    dbg.is_dap = dap_mode;
    dbg.stop_on_entry = true;
    dbg.has_stopped_entry = false;
    dbg.step_mode = dap_mode ? DEBUG_MODE_CONTINUE : DEBUG_MODE_STEP_IN;
    dbg.step_depth = 0;
    dbg.last_stop_line = -1;
    dbg.stack_depth = 0;
    dbg.dap_seq = 1;
}

void debugger_cleanup(void) {
    debugger_clear_breakpoints();
    if (dbg.source_lines) {
        free(dbg.source_lines);
        dbg.source_lines = NULL;
    }
    if (dbg.source_code) {
        free(dbg.source_code);
        dbg.source_code = NULL;
    }
    for (int i = 0; i < dbg.stack_depth; i++) {
        if (dbg.stack[i].function_name) {
            free(dbg.stack[i].function_name);
            dbg.stack[i].function_name = NULL;
        }
    }
    dbg.stack_depth = 0;
    dbg.active = false;
}

bool debugger_is_active(void) {
    return dbg.active;
}

bool debugger_is_dap(void) {
    return dbg.active && dbg.is_dap;
}

void debugger_set_stop_on_entry(bool stop) {
    dbg.stop_on_entry = stop;
}

void debugger_set_source(const char* filename, const char* source) {
    if (filename) dbg.current_file = filename;
    if (dbg.source_code) {
        free(dbg.source_code);
        dbg.source_code = NULL;
    }
    if (dbg.source_lines) {
        free(dbg.source_lines);
        dbg.source_lines = NULL;
    }
    dbg.line_count = 0;

    if (!source) {
        return;
    }

    dbg.source_code = strdup(source);
    if (!dbg.source_code) {
        return;
    }
    size_t count = 1;
    for (const char* p = source; *p; p++) {
        if (*p == '\n') count++;
    }
    if (count >= SIZE_MAX / sizeof(char*)) {
        free(dbg.source_code);
        dbg.source_code = NULL;
        return;
    }

    dbg.source_lines = (char**)malloc(sizeof(char*) * (count + 1));
    if (!dbg.source_lines) {
        free(dbg.source_code);
        dbg.source_code = NULL;
        return;
    }
    dbg.line_count = 0;

    char* line = dbg.source_code;
    for (char* p = dbg.source_code; *p; p++) {
        if (*p == '\n') {
            *p = '\0';
            if (p > line && *(p - 1) == '\r') *(p - 1) = '\0';
            dbg.source_lines[dbg.line_count++] = line;
            line = p + 1;
        }
    }
    if (*line != '\0' || dbg.line_count == 0) {
        dbg.source_lines[dbg.line_count++] = line;
    }
}

int debugger_add_breakpoint(const char* file, int line) {
    Breakpoint* bp = (Breakpoint*)malloc(sizeof(Breakpoint));
    if (!bp) return -1;
    bp->file = file ? strdup(file) : NULL;
    if (file && !bp->file) {
        free(bp);
        return -1;
    }
    bp->id = dbg.next_bp_id++;
    bp->line = line;
    bp->enabled = true;
    bp->hit_count = 0;
    bp->next = dbg.breakpoints;
    dbg.breakpoints = bp;
    return bp->id;
}

bool debugger_remove_breakpoint(int id) {
    Breakpoint** curr = &dbg.breakpoints;
    while (*curr) {
        if ((*curr)->id == id) {
            Breakpoint* to_del = *curr;
            *curr = to_del->next;
            if (to_del->file) free(to_del->file);
            free(to_del);
            return true;
        }
        curr = &(*curr)->next;
    }
    return false;
}

static void debugger_remove_breakpoints_for_file(const char* file) {
    Breakpoint** curr = &dbg.breakpoints;
    while (*curr) {
        Breakpoint* b = *curr;
        bool match = false;
        if (!file && !b->file) {
            match = true;
        } else if (file && b->file) {
#if defined(_WIN32)
            match = (strcasecmp(b->file, file) == 0);
#else
            match = (strcmp(b->file, file) == 0);
#endif
        }
        if (match) {
            *curr = b->next;
            if (b->file) free(b->file);
            free(b);
        } else {
            curr = &b->next;
        }
    }
}

void debugger_clear_breakpoints(void) {
    Breakpoint* curr = dbg.breakpoints;
    while (curr) {
        Breakpoint* next = curr->next;
        if (curr->file) free(curr->file);
        free(curr);
        curr = next;
    }
    dbg.breakpoints = NULL;
}

void debugger_list_breakpoints(void) {
    if (!dbg.breakpoints) {
        printf("No breakpoints set.\n");
        return;
    }
    printf("Num   Type          Disp Enb Address/Line  File\n");
    for (Breakpoint* b = dbg.breakpoints; b; b = b->next) {
        printf("%-5d breakpoint    keep %-3s line %-8d %s (hits: %d)\n",
               b->id, b->enabled ? "y" : "n", b->line,
               b->file ? b->file : (dbg.current_file ? dbg.current_file : "<all>"),
               b->hit_count);
    }
}

static Breakpoint* find_breakpoint(const char* file, int line) {
    for (Breakpoint* b = dbg.breakpoints; b; b = b->next) {
        if (!b->enabled) continue;
        if (b->line == line) {
            if (!b->file || !file) return b;
            const char* b_base = strrchr(b->file, '/');
            const char* b_bs = strrchr(b->file, '\\');
            if (b_bs && (!b_base || b_bs > b_base)) b_base = b_bs;
            b_base = b_base ? b_base + 1 : b->file;

            const char* f_base = strrchr(file, '/');
            const char* f_bs = strrchr(file, '\\');
            if (f_bs && (!f_base || f_bs > f_base)) f_base = f_bs;
            f_base = f_base ? f_base + 1 : file;

#if defined(_WIN32)
            if (strcasecmp(b_base, f_base) == 0) return b;
#else
            if (strcmp(b_base, f_base) == 0) return b;
#endif
        }
    }
    return NULL;
}

void debugger_push_frame(const char* fn_name, const char* file, int line, Environment* env) {
    if (dbg.stack_depth < MAX_FRAMES) {
        dbg.stack[dbg.stack_depth].function_name = strdup(fn_name ? fn_name : "<script>");
        dbg.stack[dbg.stack_depth].file = file ? file : dbg.current_file;
        dbg.stack[dbg.stack_depth].line = line;
        dbg.stack[dbg.stack_depth].env = env;
        dbg.stack_depth++;
    }
}

void debugger_pop_frame(void) {
    if (dbg.stack_depth > 0) {
        dbg.stack_depth--;
        if (dbg.stack[dbg.stack_depth].function_name) {
            free(dbg.stack[dbg.stack_depth].function_name);
            dbg.stack[dbg.stack_depth].function_name = NULL;
        }
    }
}

void debugger_update_frame_line(int line) {
    if (dbg.stack_depth > 0) {
        dbg.stack[dbg.stack_depth - 1].line = line;
    }
}

static void print_source_snippet(int current_line, int window_size) {
    if (!dbg.source_lines || dbg.line_count == 0) return;
    int start = current_line - window_size;
    if (start < 1) start = 1;
    int end = current_line + window_size;
    if ((size_t)end > dbg.line_count) end = (int)dbg.line_count;

    for (int l = start; l <= end; l++) {
        const char* mark = (l == current_line) ? "=>" : "  ";
        printf("%s %4d | %s\n", mark, l, dbg.source_lines[l - 1]);
    }
}

static void print_locals(Environment* env) {
    if (!env) {
        printf("  (no local variables)\n");
        return;
    }
    size_t shown = 0;
    Environment* curr = env;
    while (curr) {
        bool is_global = (curr->enclosing == NULL);
        for (size_t i = 0; i < curr->count; i++) {
            const char* name = curr->entries[i].key;
            Value val = curr->entries[i].value;
            if (is_global && is_native(val)) continue;
            if (is_global && (strcmp(name, "cicekli") == 0 || strcmp(name, "mete") == 0 ||
                              strcmp(name, "ccl") == 0 || strcmp(name, "cicekliscript") == 0 ||
                              strcmp(name, "args") == 0 ||
                              strcmp(name, "math") == 0 || strcmp(name, "file") == 0 ||
                              strcmp(name, "doc") == 0 || strcmp(name, "cuda") == 0)) continue;
            char* str = value_to_string(val);
            printf("  %-16s = %s  [%s]\n", name, str ? str : "null", value_type_name(val));
            if (str) free(str);
            shown++;
        }
        if (is_global) break;
        curr = curr->enclosing;
    }
    if (shown == 0) {
        printf("  (no user variables in scope)\n");
    }
}

static void print_backtrace(int current_line) {
    printf("Call stack backtrace:\n");
    int frame_idx = 0;
    for (int i = dbg.stack_depth - 1; i >= 0; i--) {
        int l = (i == dbg.stack_depth - 1) ? current_line : dbg.stack[i].line;
        printf("  #%-2d %s() at %s:%d\n", frame_idx++,
               dbg.stack[i].function_name ? dbg.stack[i].function_name : "<anonymous>",
               dbg.stack[i].file ? dbg.stack[i].file : "unknown",
               l);
    }
}

static void print_help(void) {
    printf("\nCicekliScript Debugger Commands:\n");
    printf("  s, step         Step into the next statement\n");
    printf("  n, next         Step over to the next statement in the same frame\n");
    printf("  out, finish     Step out of the current function\n");
    printf("  c, continue     Continue program execution until next breakpoint\n");
    printf("  b <line>        Set a breakpoint at line number (e.g. 'b 15')\n");
    printf("  b <file>:<line> Set a breakpoint at file:line (e.g. 'b test.ccl:15')\n");
    printf("  del <id>        Delete breakpoint by ID (e.g. 'del 1')\n");
    printf("  info b          List all active breakpoints\n");
    printf("  p <var|expr>    Print / evaluate variable or expression in current scope\n");
    printf("  locals          List all local variables with values and types\n");
    printf("  bt, backtrace   Show call stack frames\n");
    printf("  l, list [n]     Show source code around current line\n");
    printf("  h, help         Show this help message\n");
    printf("  q, quit         Abort debugging and exit immediately\n\n");
}

/* ========================================================================= */
/* Dynamic Buffer & JSON Helpers                                             */
/* ========================================================================= */

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    bool failed;
} StrBuf;

static bool sb_reserve(StrBuf* sb, size_t extra) {
    if (sb->failed) return false;
    if (sb->len == SIZE_MAX || extra > SIZE_MAX - sb->len - 1) {
        sb->failed = true;
        return false;
    }
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap) return true;
    size_t new_cap = sb->cap ? sb->cap : 128;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char* next = (char*)realloc(sb->data, new_cap);
    if (!next) {
        sb->failed = true;
        return false;
    }
    sb->data = next;
    sb->cap = new_cap;
    return true;
}

static bool sb_append_n(StrBuf* sb, const char* s, size_t n) {
    if (!s || n == 0) {
        if (!sb->failed && !sb->data) {
            if (!sb_reserve(sb, 0)) return false;
            sb->data[0] = '\0';
        }
        return !sb->failed;
    }
    if (!sb_reserve(sb, n)) return false;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return true;
}

static bool sb_append(StrBuf* sb, const char* s) {
    return sb_append_n(sb, s, s ? strlen(s) : 0);
}

static bool sb_append_char(StrBuf* sb, char c) {
    return sb_append_n(sb, &c, 1);
}

static bool sb_appendf(StrBuf* sb, const char* fmt, ...) {
    if (sb->failed) return false;
    va_list args;
    va_start(args, fmt);
    va_list args_copy;
    va_copy(args_copy, args);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) {
        va_end(args_copy);
        sb->failed = true;
        return false;
    }
    if (!sb_reserve(sb, (size_t)n)) {
        va_end(args_copy);
        return false;
    }
    int written = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, args_copy);
    va_end(args_copy);
    if (written < 0 || (size_t)written > sb->cap - sb->len - 1) {
        sb->failed = true;
        return false;
    }
    sb->len += (size_t)written;
    sb->data[sb->len] = '\0';
    return true;
}

static void sb_free(StrBuf* sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->failed = false;
}

static bool sb_append_json_escaped(StrBuf* sb, const char* s) {
    if (!s) return sb_append_n(sb, "", 0);
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"':  if (!sb_append_n(sb, "\\\"", 2)) return false; break;
            case '\\': if (!sb_append_n(sb, "\\\\", 2)) return false; break;
            case '\b': if (!sb_append_n(sb, "\\b", 2)) return false; break;
            case '\f': if (!sb_append_n(sb, "\\f", 2)) return false; break;
            case '\n': if (!sb_append_n(sb, "\\n", 2)) return false; break;
            case '\r': if (!sb_append_n(sb, "\\r", 2)) return false; break;
            case '\t': if (!sb_append_n(sb, "\\t", 2)) return false; break;
            default:
                if (c < 0x20) {
                    if (!sb_appendf(sb, "\\u%04x", (unsigned int)c)) return false;
                } else {
                    if (!sb_append_char(sb, (char)c)) return false;
                }
                break;
        }
    }
    if (!sb->data) return sb_append_n(sb, "", 0);
    return !sb->failed;
}

static const char* json_skip_ws(const char* p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static int json_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool json_parse_hex4(const char* p, uint32_t* out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int d = json_hex_val(p[i]);
        if (d < 0) return false;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return true;
}

static bool sb_append_utf8(StrBuf* sb, uint32_t cp) {
    if (cp == 0) {
        return false;
    } else if (cp <= 0x7F) {
        return sb_append_char(sb, (char)cp);
    } else if (cp <= 0x7FF) {
        char b[2] = {
            (char)(0xC0 | (cp >> 6)),
            (char)(0x80 | (cp & 0x3F))
        };
        return sb_append_n(sb, b, 2);
    } else if (cp <= 0xFFFF) {
        char b[3] = {
            (char)(0xE0 | (cp >> 12)),
            (char)(0x80 | ((cp >> 6) & 0x3F)),
            (char)(0x80 | (cp & 0x3F))
        };
        return sb_append_n(sb, b, 3);
    } else if (cp <= 0x10FFFF) {
        char b[4] = {
            (char)(0xF0 | (cp >> 18)),
            (char)(0x80 | ((cp >> 12) & 0x3F)),
            (char)(0x80 | ((cp >> 6) & 0x3F)),
            (char)(0x80 | (cp & 0x3F))
        };
        return sb_append_n(sb, b, 4);
    }
    return false;
}

static char* json_decode_string(const char** pp) {
    const char* p = json_skip_ws(*pp);
    if (!p || *p != '"') return NULL;
    p++;
    StrBuf sb = {0};
    sb_append_n(&sb, "", 0);
    while (*p && !sb.failed) {
        if (*p == '"') {
            *pp = p + 1;
            if (sb.failed) {
                sb_free(&sb);
                return NULL;
            }
            return sb.data;
        }
        if (*p == '\\') {
            p++;
            switch (*p) {
                case '"':  sb_append_char(&sb, '"'); p++; break;
                case '\\': sb_append_char(&sb, '\\'); p++; break;
                case '/':  sb_append_char(&sb, '/'); p++; break;
                case 'b':  sb_append_char(&sb, '\b'); p++; break;
                case 'f':  sb_append_char(&sb, '\f'); p++; break;
                case 'n':  sb_append_char(&sb, '\n'); p++; break;
                case 'r':  sb_append_char(&sb, '\r'); p++; break;
                case 't':  sb_append_char(&sb, '\t'); p++; break;
                case 'u': {
                    uint32_t u1 = 0;
                    if (!json_parse_hex4(p + 1, &u1)) {
                        sb_free(&sb);
                        return NULL;
                    }
                    p += 5;
                    uint32_t cp = u1;
                    if (u1 >= 0xD800 && u1 <= 0xDBFF) {
                        uint32_t u2 = 0;
                        if (p[0] != '\\' || p[1] != 'u' || !json_parse_hex4(p + 2, &u2) ||
                            u2 < 0xDC00 || u2 > 0xDFFF) {
                            sb_free(&sb);
                            return NULL;
                        }
                        p += 6;
                        cp = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                    } else if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                        sb_free(&sb);
                        return NULL;
                    }
                    if (!sb_append_utf8(&sb, cp)) {
                        sb_free(&sb);
                        return NULL;
                    }
                    break;
                }
                default:
                    sb_free(&sb);
                    return NULL;
            }
        } else {
            sb_append_char(&sb, *p++);
        }
    }
    sb_free(&sb);
    return NULL;
}

static const char* json_skip_string(const char* p) {
    if (!p || *p != '"') return NULL;
    p++;
    while (*p) {
        if (*p == '\\') {
            p++;
            if (!*p) return NULL;
            p++;
        } else if (*p == '"') {
            return p + 1;
        } else {
            p++;
        }
    }
    return NULL;
}

static const char* json_skip_value(const char* p) {
    p = json_skip_ws(p);
    if (!p || !*p) return NULL;
    if (*p == '"') return json_skip_string(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = json_skip_string(p);
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    return p;
}

static const char* json_find_field(const char* obj, const char* target_key) {
    const char* p = json_skip_ws(obj);
    if (!p || *p != '{' || !target_key) return NULL;
    p++;
    for (;;) {
        p = json_skip_ws(p);
        if (!p || !*p || *p == '}') return NULL;
        if (*p != '"') return NULL;
        char* key = json_decode_string(&p);
        if (!key) return NULL;
        p = json_skip_ws(p);
        if (!p || *p != ':') {
            free(key);
            return NULL;
        }
        p = json_skip_ws(p + 1);
        if (strcmp(key, target_key) == 0) {
            free(key);
            return p;
        }
        free(key);
        p = json_skip_value(p);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (!p || *p == '}') return NULL;
        if (*p != ',') return NULL;
        p++;
    }
}

static char* json_get_string(const char* obj, const char* key) {
    const char* val = json_find_field(obj, key);
    if (!val || *val != '"') return NULL;
    return json_decode_string(&val);
}

static const char* json_find_object(const char* obj, const char* key) {
    const char* val = json_find_field(obj, key);
    if (!val || *val != '{') return NULL;
    return val;
}

static int json_get_int(const char* obj, const char* key, int default_val) {
    const char* val = json_find_field(obj, key);
    if (!val) return default_val;
    errno = 0;
    char* endptr = NULL;
    long v = strtol(val, &endptr, 10);
    if (endptr == val || errno == ERANGE || v < INT_MIN || v > INT_MAX) {
        return default_val;
    }
    return (int)v;
}

static bool json_get_bool(const char* obj, const char* key, bool* out) {
    const char* val = json_find_field(obj, key);
    if (!val) return false;
    if (strncmp(val, "true", 4) == 0 &&
        (val[4] == '\0' || val[4] == ',' || val[4] == '}' || val[4] == ']' ||
         val[4] == ' ' || val[4] == '\t' || val[4] == '\r' || val[4] == '\n')) {
        if (out) *out = true;
        return true;
    }
    if (strncmp(val, "false", 5) == 0 &&
        (val[5] == '\0' || val[5] == ',' || val[5] == '}' || val[5] == ']' ||
         val[5] == ' ' || val[5] == '\t' || val[5] == '\r' || val[5] == '\n')) {
        if (out) *out = false;
        return true;
    }
    return false;
}

/* ========================================================================= */
/* DAP (Debug Adapter Protocol) JSON Communication                           */
/* ========================================================================= */

static void dap_send_raw(const char* json) {
    size_t len = strlen(json);
    printf("Content-Length: %zu\r\n\r\n%s", len, json);
    fflush(stdout);
}

void debugger_dap_output(const char* category, const char* text) {
    if (!dbg.active || !dbg.is_dap || !text) return;
    StrBuf sb = {0};
    sb_appendf(&sb, "{\"seq\":%d,\"type\":\"event\",\"event\":\"output\",\"body\":{\"category\":\"",
               dbg.dap_seq++);
    sb_append_json_escaped(&sb, category ? category : "stdout");
    sb_append(&sb, "\",\"output\":\"");
    sb_append_json_escaped(&sb, text);
    sb_append(&sb, "\"}}");
    if (!sb.failed && sb.data) {
        dap_send_raw(sb.data);
    }
    sb_free(&sb);
}

static void dap_send_response(int request_seq, const char* command, bool success, const char* body_json) {
    StrBuf sb = {0};
    sb_appendf(&sb, "{\"seq\":%d,\"type\":\"response\",\"request_seq\":%d,\"command\":\"",
               dbg.dap_seq++, request_seq);
    sb_append_json_escaped(&sb, command ? command : "");
    sb_appendf(&sb, "\",\"success\":%s", success ? "true" : "false");
    if (body_json && body_json[0] != '\0') {
        sb_append(&sb, ",\"body\":");
        sb_append(&sb, body_json);
    }
    sb_append_char(&sb, '}');
    if (!sb.failed && sb.data) {
        dap_send_raw(sb.data);
    }
    sb_free(&sb);
}

static void dap_send_stopped_event(const char* reason, int line) {
    (void)line;
    StrBuf sb = {0};
    sb_appendf(&sb, "{\"seq\":%d,\"type\":\"event\",\"event\":\"stopped\",\"body\":{\"reason\":\"",
               dbg.dap_seq++);
    sb_append_json_escaped(&sb, reason ? reason : "step");
    sb_append(&sb, "\",\"threadId\":1,\"allThreadsStopped\":true}}");
    if (!sb.failed && sb.data) {
        dap_send_raw(sb.data);
    }
    sb_free(&sb);
}

static char* dap_read_message(void) {
    char header[256];
    long content_length = 0;

    for (;;) {
        if (!fgets(header, sizeof(header), stdin)) return NULL;
        if (strncmp(header, "Content-Length:", 15) == 0) {
            content_length = strtol(header + 15, NULL, 10);
        } else if (strcmp(header, "\r\n") == 0 || strcmp(header, "\n") == 0) {
            break;
        }
    }

    if (content_length <= 0 || content_length > 10 * 1024 * 1024) return NULL;

    size_t target_len = (size_t)content_length;
    char* content = (char*)malloc(target_len + 1);
    if (!content) return NULL;

    size_t total_read = 0;
    while (total_read < target_len) {
        size_t n = fread(content + total_read, 1, target_len - total_read, stdin);
        if (n == 0) break;
        total_read += n;
    }
    if (ferror(stdin) || total_read != target_len) {
        free(content);
        return NULL;
    }
    content[total_read] = '\0';
    return content;
}

static bool dap_handle_command(const char* json, Environment* env, int current_line,
                               bool* out_resume, bool* out_terminate) {
    *out_resume = false;
    *out_terminate = false;

    char* cmd = json_get_string(json, "command");
    if (!cmd) return true;

    int seq = json_get_int(json, "seq", 1);

    if (strcmp(cmd, "threads") == 0) {
        dap_send_response(seq, cmd, true, "{\"threads\":[{\"id\":1,\"name\":\"Main Thread\"}]}");
    } else if (strcmp(cmd, "stackTrace") == 0) {
        StrBuf frames = {0};
        sb_append(&frames, "{\"stackFrames\":[");

        int top_line = current_line;
        for (int i = dbg.stack_depth - 1; i >= 0 && !frames.failed; i--) {
            int l = (i == dbg.stack_depth - 1) ? top_line : dbg.stack[i].line;
            const char* fn = dbg.stack[i].function_name ? dbg.stack[i].function_name : "<script>";
            const char* path = dbg.stack[i].file ? dbg.stack[i].file : (dbg.current_file ? dbg.current_file : "");

            const char* b_base = strrchr(path, '/');
            const char* b_bs = strrchr(path, '\\');
            if (b_bs && (!b_base || b_bs > b_base)) b_base = b_bs;
            b_base = b_base ? b_base + 1 : path;

            sb_appendf(&frames, "%s{\"id\":%d,\"name\":\"",
                       (i == dbg.stack_depth - 1) ? "" : ",", i + 1);
            sb_append_json_escaped(&frames, fn);
            sb_append(&frames, "\",\"source\":{\"name\":\"");
            sb_append_json_escaped(&frames, b_base);
            sb_append(&frames, "\",\"path\":\"");
            sb_append_json_escaped(&frames, path);
            sb_appendf(&frames, "\"},\"line\":%d,\"column\":1}", l);
        }
        sb_appendf(&frames, "],\"totalFrames\":%d}", dbg.stack_depth);
        if (frames.failed || !frames.data) {
            dap_send_response(seq, cmd, false, NULL);
        } else {
            dap_send_response(seq, cmd, true, frames.data);
        }
        sb_free(&frames);
    } else if (strcmp(cmd, "scopes") == 0) {
        dap_send_response(seq, cmd, true,
                          "{\"scopes\":[{\"name\":\"Locals\",\"variablesReference\":1000,\"expensive\":false}]}");
    } else if (strcmp(cmd, "variables") == 0) {
        StrBuf vars = {0};
        sb_append(&vars, "{\"variables\":[");
        size_t added = 0;

        Environment* curr_env = env;
        while (curr_env && !vars.failed) {
            bool is_global = (curr_env->enclosing == NULL);
            for (size_t i = 0; i < curr_env->count && !vars.failed; i++) {
                const char* k = curr_env->entries[i].key;
                Value v = curr_env->entries[i].value;
                if (is_global && is_native(v)) continue;
                if (is_global && (strcmp(k, "cicekli") == 0 || strcmp(k, "mete") == 0 ||
                                  strcmp(k, "ccl") == 0 || strcmp(k, "cicekliscript") == 0 ||
                                  strcmp(k, "args") == 0 ||
                                  strcmp(k, "math") == 0 || strcmp(k, "file") == 0 ||
                                  strcmp(k, "doc") == 0 || strcmp(k, "cuda") == 0)) continue;
                char* v_str = value_to_string(v);
                sb_append(&vars, (added++ == 0) ? "{\"name\":\"" : ",{\"name\":\"");
                sb_append_json_escaped(&vars, k);
                sb_append(&vars, "\",\"value\":\"");
                sb_append_json_escaped(&vars, v_str ? v_str : "null");
                sb_append(&vars, "\",\"type\":\"");
                sb_append_json_escaped(&vars, value_type_name(v));
                sb_append(&vars, "\",\"variablesReference\":0}");
                if (v_str) free(v_str);
            }
            if (is_global) break;
            curr_env = curr_env->enclosing;
        }
        sb_append(&vars, "]}");
        if (vars.failed || !vars.data) {
            dap_send_response(seq, cmd, false, NULL);
        } else {
            dap_send_response(seq, cmd, true, vars.data);
        }
        sb_free(&vars);
    } else if (strcmp(cmd, "next") == 0) {
        dbg.step_mode = DEBUG_MODE_STEP_OVER;
        dbg.step_depth = dbg.stack_depth;
        dap_send_response(seq, cmd, true, NULL);
        *out_resume = true;
    } else if (strcmp(cmd, "stepIn") == 0) {
        dbg.step_mode = DEBUG_MODE_STEP_IN;
        dap_send_response(seq, cmd, true, NULL);
        *out_resume = true;
    } else if (strcmp(cmd, "stepOut") == 0) {
        dbg.step_mode = DEBUG_MODE_STEP_OUT;
        dbg.step_depth = dbg.stack_depth;
        dap_send_response(seq, cmd, true, NULL);
        *out_resume = true;
    } else if (strcmp(cmd, "continue") == 0) {
        dbg.step_mode = DEBUG_MODE_CONTINUE;
        dap_send_response(seq, cmd, true, "{\"allThreadsContinued\":true}");
        *out_resume = true;
    } else if (strcmp(cmd, "pause") == 0) {
        dbg.step_mode = DEBUG_MODE_STEP_IN;
        dap_send_response(seq, cmd, true, NULL);
    } else if (strcmp(cmd, "evaluate") == 0) {
        const char* args_obj = json_find_object(json, "arguments");
        const char* scope = args_obj ? args_obj : json;
        char* expr_text = json_get_string(scope, "expression");

        Value out_val;
        if (expr_text && env && env_get(env, expr_text, &out_val)) {
            char* val_str = value_to_string(out_val);
            StrBuf body = {0};
            sb_append(&body, "{\"result\":\"");
            sb_append_json_escaped(&body, val_str ? val_str : "null");
            sb_append(&body, "\",\"type\":\"");
            sb_append_json_escaped(&body, value_type_name(out_val));
            sb_append(&body, "\",\"variablesReference\":0}");
            if (val_str) free(val_str);
            if (body.failed || !body.data) {
                dap_send_response(seq, cmd, false, NULL);
            } else {
                dap_send_response(seq, cmd, true, body.data);
            }
            sb_free(&body);
        } else {
            dap_send_response(seq, cmd, true, "{\"result\":\"<undefined>\",\"variablesReference\":0}");
        }
        free(expr_text);
    } else if (strcmp(cmd, "disconnect") == 0 || strcmp(cmd, "terminate") == 0) {
        dap_send_response(seq, cmd, true, NULL);
        *out_terminate = true;
    } else {
        dap_send_response(seq, cmd, true, NULL);
    }
    free(cmd);
    return true;
}

int debugger_run_dap(void) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    debugger_init(true);
    int exit_code = 1;
    char* src = NULL;
    Stmt** stmts = NULL;
    char program_path[1024] = "";
    bool stop_on_entry = true;

    // Phase 1: Wait for initialize, launch, setBreakpoints, configurationDone
    while (true) {
        char* msg = dap_read_message();
        if (!msg) goto cleanup;

        char* cmd = json_get_string(msg, "command");
        const char* cmd_name = cmd ? cmd : "";
        int seq = json_get_int(msg, "seq", 1);

        if (strcmp(cmd_name, "initialize") == 0) {
            dap_send_response(seq, cmd_name, true,
                              "{\"supportsConfigurationDoneRequest\":true,\"supportsEvaluateForHovers\":true}");
            char ev[256];
            snprintf(ev, sizeof(ev), "{\"seq\":%d,\"type\":\"event\",\"event\":\"initialized\"}", dbg.dap_seq++);
            dap_send_raw(ev);
        } else if (strcmp(cmd_name, "launch") == 0) {
            const char* args_obj = json_find_object(msg, "arguments");
            const char* scope = args_obj ? args_obj : msg;
            char* parsed_prog = json_get_string(scope, "program");
            if (parsed_prog) {
                size_t plen = strlen(parsed_prog);
                if (plen >= sizeof(program_path)) {
                    free(parsed_prog);
                    dap_send_response(seq, cmd_name, false, "{\"message\":\"Program path too long\"}");
                    free(cmd);
                    free(msg);
                    continue;
                }
                memcpy(program_path, parsed_prog, plen + 1);
                free(parsed_prog);
            }
            bool parsed_stop = true;
            if (json_get_bool(scope, "stopOnEntry", &parsed_stop)) {
                stop_on_entry = parsed_stop;
            }
            dbg.stop_on_entry = stop_on_entry;
            dap_send_response(seq, cmd_name, true, NULL);
        } else if (strcmp(cmd_name, "setBreakpoints") == 0) {
            const char* args_obj = json_find_object(msg, "arguments");
            const char* scope = args_obj ? args_obj : msg;
            const char* source_obj = json_find_object(scope, "source");
            char bp_file[1024] = "";
            char* parsed_path = source_obj ? json_get_string(source_obj, "path") : NULL;
            if (!parsed_path) {
                parsed_path = json_get_string(scope, "path");
            }
            if (parsed_path) {
                size_t plen = strlen(parsed_path);
                if (plen >= sizeof(bp_file)) {
                    free(parsed_path);
                    dap_send_response(seq, cmd_name, false, "{\"message\":\"Breakpoint path too long\"}");
                    free(cmd);
                    free(msg);
                    continue;
                }
                memcpy(bp_file, parsed_path, plen + 1);
                free(parsed_path);
            }

            if (bp_file[0] != '\0') {
                debugger_remove_breakpoints_for_file(bp_file);
            } else {
                debugger_clear_breakpoints();
            }

            StrBuf res_body = {0};
            sb_append(&res_body, "{\"breakpoints\":[");
            size_t bp_added = 0;

            const char* lines_val = json_find_field(scope, "lines");
            if (lines_val && *lines_val == '[') {
                const char* p = json_skip_ws(lines_val + 1);
                while (p && *p && *p != ']' && !res_body.failed) {
                    errno = 0;
                    char* endptr = NULL;
                    long line_num = strtol(p, &endptr, 10);
                    if (endptr != p && errno != ERANGE && line_num > 0 && line_num <= INT_MAX) {
                        int bp_id = debugger_add_breakpoint(bp_file[0] ? bp_file : NULL, (int)line_num);
                        sb_appendf(&res_body, "%s{\"verified\":%s,\"line\":%ld}",
                                   (bp_added++ == 0) ? "" : ",",
                                   bp_id >= 0 ? "true" : "false", line_num);
                        p = endptr;
                    } else if (endptr != p) {
                        p = endptr;
                    } else {
                        p = json_skip_value(p);
                        if (!p) break;
                    }
                    p = json_skip_ws(p);
                    if (p && *p == ',') {
                        p = json_skip_ws(p + 1);
                    } else {
                        break;
                    }
                }
            }
            sb_append(&res_body, "]}");
            if (res_body.failed || !res_body.data) {
                dap_send_response(seq, cmd_name, false, NULL);
            } else {
                dap_send_response(seq, cmd_name, true, res_body.data);
            }
            sb_free(&res_body);
        } else if (strcmp(cmd_name, "setExceptionBreakpoints") == 0) {
            dap_send_response(seq, cmd_name, true, NULL);
        } else if (strcmp(cmd_name, "configurationDone") == 0) {
            dap_send_response(seq, cmd_name, true, NULL);
            free(cmd);
            free(msg);
            break;
        } else if (strcmp(cmd_name, "disconnect") == 0 || strcmp(cmd_name, "terminate") == 0) {
            dap_send_response(seq, cmd_name, true, NULL);
            free(cmd);
            free(msg);
            exit_code = 0;
            goto cleanup;
        } else {
            dap_send_response(seq, cmd_name, true, NULL);
        }

        free(cmd);
        free(msg);
    }

    if (program_path[0] == '\0') {
        goto cleanup;
    }

    FILE* f = fopen(program_path, "rb");
    if (!f) goto cleanup;
    if (fseek(f, 0L, SEEK_END) != 0) {
        fclose(f);
        goto cleanup;
    }
    long size = ftell(f);
    if (size < 0 || (unsigned long)size >= (unsigned long)SIZE_MAX) {
        fclose(f);
        goto cleanup;
    }
    if (fseek(f, 0L, SEEK_SET) != 0) {
        fclose(f);
        goto cleanup;
    }
    src = (char*)malloc((size_t)size + 1);
    if (!src) {
        fclose(f);
        goto cleanup;
    }
    size_t bytes_read = fread(src, 1, (size_t)size, f);
    if (ferror(f) || bytes_read != (size_t)size) {
        fclose(f);
        goto cleanup;
    }
    src[bytes_read] = '\0';
    fclose(f);

    debugger_set_source(program_path, src);

    Parser parser;
    parser_init(&parser, src);
    size_t count = 0;
    stmts = parse_program(&parser, &count);

    if (parser.had_error) {
        goto cleanup;
    }

    Environment* global_env = init_global_environment();
    debugger_push_frame("<script>", program_path, 1, global_env);

    EvalResult res = eval_statements(stmts, count, global_env);

    char term_ev[256];
    snprintf(term_ev, sizeof(term_ev), "{\"seq\":%d,\"type\":\"event\",\"event\":\"terminated\"}", dbg.dap_seq++);
    dap_send_raw(term_ev);

    char exit_ev[256];
    snprintf(exit_ev, sizeof(exit_ev),
             "{\"seq\":%d,\"type\":\"event\",\"event\":\"exited\",\"body\":{\"exitCode\":%d}}",
             dbg.dap_seq++, res.type == RES_ERROR ? 1 : 0);
    dap_send_raw(exit_ev);

    exit_code = (res.type == RES_ERROR) ? 1 : 0;

cleanup:
    free(stmts);
    free(src);
    debugger_cleanup();
    return exit_code;
}

/* ========================================================================= */
/* Core Statement Interceptor                                                */
/* ========================================================================= */

void debugger_on_statement(Stmt* stmt, Environment* env) {
    if (!dbg.active || !stmt || stmt->line <= 0) return;

    // Filter sub-statements or block wrapper repeats on the exact same line
    if (stmt->type == STMT_BLOCK) return;
    if (stmt->line == dbg.last_stop_line) return;

    bool should_stop = false;
    const char* stop_reason = "step";

    // 1. Check entry stop
    if (dbg.stop_on_entry && !dbg.has_stopped_entry) {
        dbg.has_stopped_entry = true;
        should_stop = true;
        stop_reason = "entry";
    }

    // 2. Check line breakpoint
    Breakpoint* bp = find_breakpoint(dbg.current_file, stmt->line);
    if (bp) {
        bp->hit_count++;
        should_stop = true;
        stop_reason = "breakpoint";
    }

    // 3. Check stepping mode
    if (!should_stop) {
        if (dbg.step_mode == DEBUG_MODE_STEP_IN) {
            should_stop = true;
            stop_reason = "step";
        } else if (dbg.step_mode == DEBUG_MODE_STEP_OVER && dbg.stack_depth <= dbg.step_depth) {
            should_stop = true;
            stop_reason = "step";
        } else if (dbg.step_mode == DEBUG_MODE_STEP_OUT && dbg.stack_depth < dbg.step_depth) {
            should_stop = true;
            stop_reason = "step";
        }
    }

    if (!should_stop) return;

    dbg.last_stop_line = stmt->line;
    debugger_update_frame_line(stmt->line);

    /* --- Mode A: VS Code DAP Mode --- */
    if (dbg.is_dap) {
        dap_send_stopped_event(stop_reason, stmt->line);
        for (;;) {
            char* msg = dap_read_message();
            if (!msg) break;
            bool resume = false;
            bool terminate = false;
            dap_handle_command(msg, env, stmt->line, &resume, &terminate);
            free(msg);
            if (terminate) {
                debugger_cleanup();
                exit(0);
            }
            if (resume) break;
        }
        return;
    }

    /* --- Mode B: Interactive English CLI Debugger --- */
    const char* fn_name = (dbg.stack_depth > 0 && dbg.stack[dbg.stack_depth - 1].function_name)
                              ? dbg.stack[dbg.stack_depth - 1].function_name
                              : "main";

    if (strcmp(stop_reason, "breakpoint") == 0 && bp) {
        printf("\n\033[1;33m[Breakpoint %d Hit]\033[0m %s:%d in function '%s'\n",
               bp->id, dbg.current_file ? dbg.current_file : "<file>", stmt->line, fn_name);
    } else {
        printf("\n\033[1;36m[Stopped (%s)]\033[0m %s:%d in function '%s'\n",
               stop_reason, dbg.current_file ? dbg.current_file : "<file>", stmt->line, fn_name);
    }

    print_source_snippet(stmt->line, 2);

    char input[512];
    static char last_cmd[64] = "n";

    for (;;) {
        printf("\033[1;32m(ccl-dbg)\033[0m ");
        fflush(stdout);

        if (!fgets(input, sizeof(input), stdin)) {
            printf("\n");
            exit(0);
        }

        // Strip trailing whitespace
        size_t len = strlen(input);
        while (len > 0 && (input[len - 1] == '\n' || input[len - 1] == '\r' || input[len - 1] == ' ')) {
            input[--len] = '\0';
        }

        // Repeat last command on empty enter (for s, n, c)
        if (len == 0) {
            strncpy(input, last_cmd, sizeof(input) - 1);
            input[sizeof(input) - 1] = '\0';
        }

        // Skip leading spaces
        char* cmd = input;
        while (*cmd && isspace((unsigned char)*cmd)) cmd++;
        if (*cmd == '\0') continue;

        if (strcmp(cmd, "s") == 0 || strcmp(cmd, "step") == 0 || strcmp(cmd, "stepin") == 0) {
            strcpy(last_cmd, "s");
            dbg.step_mode = DEBUG_MODE_STEP_IN;
            break;
        } else if (strcmp(cmd, "n") == 0 || strcmp(cmd, "next") == 0 || strcmp(cmd, "stepover") == 0) {
            strcpy(last_cmd, "n");
            dbg.step_mode = DEBUG_MODE_STEP_OVER;
            dbg.step_depth = dbg.stack_depth;
            break;
        } else if (strcmp(cmd, "out") == 0 || strcmp(cmd, "finish") == 0 || strcmp(cmd, "stepout") == 0) {
            strcpy(last_cmd, "out");
            dbg.step_mode = DEBUG_MODE_STEP_OUT;
            dbg.step_depth = dbg.stack_depth;
            break;
        } else if (strcmp(cmd, "c") == 0 || strcmp(cmd, "continue") == 0) {
            strcpy(last_cmd, "c");
            dbg.step_mode = DEBUG_MODE_CONTINUE;
            break;
        } else if (strncmp(cmd, "b ", 2) == 0 || strncmp(cmd, "break ", 6) == 0) {
            char* arg = cmd + (cmd[1] == ' ' ? 2 : 6);
            while (*arg && isspace((unsigned char)*arg)) arg++;
            char* colon = strchr(arg, ':');
            if (colon) {
                *colon = '\0';
                int line_num = atoi(colon + 1);
                int id = debugger_add_breakpoint(arg, line_num);
                printf("Breakpoint %d set at %s:%d\n", id, arg, line_num);
            } else {
                int line_num = atoi(arg);
                if (line_num > 0) {
                    int id = debugger_add_breakpoint(dbg.current_file, line_num);
                    printf("Breakpoint %d set at %s:%d\n", id, dbg.current_file ? dbg.current_file : "<file>", line_num);
                } else {
                    printf("Invalid line number: %s\n", arg);
                }
            }
        } else if (strncmp(cmd, "del", 3) == 0) {
            char* arg = cmd + 3;
            while (*arg && isspace((unsigned char)*arg)) arg++;
            if (*arg == '\0') {
                debugger_clear_breakpoints();
                printf("All breakpoints deleted.\n");
            } else {
                int id = atoi(arg);
                if (debugger_remove_breakpoint(id)) {
                    printf("Breakpoint %d deleted.\n", id);
                } else {
                    printf("No breakpoint found with ID %d.\n", id);
                }
            }
        } else if (strcmp(cmd, "info b") == 0 || strcmp(cmd, "breakpoints") == 0) {
            debugger_list_breakpoints();
        } else if (strcmp(cmd, "locals") == 0 || strcmp(cmd, "info locals") == 0) {
            printf("Local variables in '%s':\n", fn_name);
            print_locals(env);
        } else if (strncmp(cmd, "p ", 2) == 0 || strncmp(cmd, "print ", 6) == 0) {
            char* expr_str = cmd + (cmd[1] == ' ' ? 2 : 6);
            while (*expr_str && isspace((unsigned char)*expr_str)) expr_str++;
            Value val;
            if (env && env_get(env, expr_str, &val)) {
                char* s = value_to_string(val);
                printf("$ = %s  [%s]\n", s ? s : "null", value_type_name(val));
                if (s) free(s);
            } else {
                size_t expr_len = strlen(expr_str);
                char* eval_code = (char*)malloc(expr_len + 2);
                if (!eval_code) {
                    printf("Out of memory while evaluating expression.\n");
                    continue;
                }
                memcpy(eval_code, expr_str, expr_len);
                eval_code[expr_len] = ';';
                eval_code[expr_len + 1] = '\0';
                Parser parser;
                parser_init(&parser, eval_code);
                Stmt* parsed_stmt = parse_statement(&parser);
                if (parsed_stmt && !parser.had_error) {
                    if (parsed_stmt->type == STMT_EXPR) {
                        bool err = false;
                        Value res = eval_expression(parsed_stmt->as.expr, env, &err);
                        if (!err) {
                            char* s = value_to_string(res);
                            printf("$ = %s  [%s]\n", s ? s : "null", value_type_name(res));
                            if (s) free(s);
                        } else {
                            printf("Evaluation error for: %s\n", expr_str);
                        }
                    } else {
                        EvalResult res = eval_statement(parsed_stmt, env);
                        if (res.type != RES_ERROR) {
                            printf("Statement executed successfully.\n");
                        }
                    }
                } else {
                    printf("Unknown variable or syntax error in expression: '%s'\n", expr_str);
                }
                if (parser.current.string_value) {
                    free(parser.current.string_value);
                    parser.current.string_value = NULL;
                }
                if (parser.previous.string_value) {
                    free(parser.previous.string_value);
                    parser.previous.string_value = NULL;
                }
                free(eval_code);
            }
        } else if (strcmp(cmd, "bt") == 0 || strcmp(cmd, "backtrace") == 0 || strcmp(cmd, "stack") == 0) {
            print_backtrace(stmt->line);
        } else if (strcmp(cmd, "l") == 0 || (cmd[0] == 'l' && isspace((unsigned char)cmd[1])) ||
                   strcmp(cmd, "list") == 0 || (strncmp(cmd, "list", 4) == 0 && isspace((unsigned char)cmd[4]))) {
            int span = 5;
            char* arg = (cmd[1] == '\0' || isspace((unsigned char)cmd[1])) ? cmd + 1 : cmd + 4;
            while (*arg && isspace((unsigned char)*arg)) arg++;
            if (*arg) span = atoi(arg);
            if (span < 1) span = 5;
            print_source_snippet(stmt->line, span);
        } else if (strcmp(cmd, "h") == 0 || strcmp(cmd, "help") == 0) {
            print_help();
        } else if (strcmp(cmd, "q") == 0 || strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
            printf("Debugger session terminated.\n");
            exit(0);
        } else {
            printf("Unknown command: '%s'. Type 'help' for available commands.\n", cmd);
        }
    }
}
