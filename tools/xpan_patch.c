/*
 * xpan-patch: minimal, byte-preserving XPAN config patcher for C17 (7.x).
 *
 * The module no longer ships a whole patched C17 config set. Instead this
 * static helper reads the device's current stock config files and applies only
 * the XPAN-required changes, preserving every other byte (including new
 * palette/filter tags, comments and duplicate vendor tags).
 *
 * Usage:
 *   xpan-patch unit    <stock camera_unit_config>                <out>
 *   xpan-patch feature <stock camera_unit_feature_config.protobuf> <out>
 *   xpan-patch vendor  <stock oplus_camera_config>               <out>
 *
 * Exit codes: 0 success, 2 refused/failed (nothing usable written).
 * Inputs are bounded to 8 MiB; outputs to 16 MiB.
 */
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_INPUT (8u * 1024u * 1024u)
#define MAX_OUTPUT (16u * 1024u * 1024u)
#define MAX_DEPTH 64

static void fail(const char *message) {
    fprintf(stderr, "xpan-patch: %s\n", message);
    exit(2);
}

static void fail2(const char *message, const char *detail) {
    fprintf(stderr, "xpan-patch: %s: %s\n", message, detail);
    exit(2);
}

typedef struct {
    unsigned char *p;
    size_t n;
    size_t cap;
} Buf;

static void b_reserve(Buf *b, size_t extra) {
    if (extra > MAX_OUTPUT || b->n > MAX_OUTPUT - extra) fail("output exceeds size bound");
    size_t need = b->n + extra;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < need) {
        if (cap > MAX_OUTPUT / 2) { cap = MAX_OUTPUT; break; }
        cap *= 2;
    }
    unsigned char *p = (unsigned char *)realloc(b->p, cap);
    if (!p) fail("out of memory");
    b->p = p;
    b->cap = cap;
}

static void b_add(Buf *b, const void *data, size_t len) {
    if (!len) return;
    b_reserve(b, len);
    memcpy(b->p + b->n, data, len);
    b->n += len;
}

static void b_addc(Buf *b, unsigned char c) {
    b_reserve(b, 1);
    b->p[b->n++] = c;
}

static void b_adds(Buf *b, const char *s) { b_add(b, s, strlen(s)); }

static unsigned char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) fail2("cannot open input", path);
    if (fseek(f, 0, SEEK_END) != 0) fail2("cannot seek input", path);
    long size = ftell(f);
    if (size < 0) fail2("cannot size input", path);
    if ((unsigned long)size > MAX_INPUT) fail("input exceeds 8 MiB bound");
    if (fseek(f, 0, SEEK_SET) != 0) fail2("cannot rewind input", path);
    unsigned char *data = (unsigned char *)malloc((size_t)size + 1);
    if (!data) fail("out of memory");
    if (size > 0 && fread(data, 1, (size_t)size, f) != (size_t)size) fail2("short read", path);
    if (fclose(f) != 0) fail2("cannot close input", path);
    data[size] = 0;
    *len = (size_t)size;
    return data;
}

static void write_file(const char *path, const unsigned char *data, size_t len) {
    if (len > MAX_OUTPUT) fail("output exceeds size bound");
    FILE *f = fopen(path, "wb");
    if (!f) fail2("cannot create output", path);
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        remove(path);
        fail2("short write", path);
    }
    if (fclose(f) != 0) {
        remove(path);
        fail2("cannot close output", path);
    }
}

/* ---------------------------------------------------------------- JSON ---- */

typedef struct {
    size_t kstart, kend; /* inside quotes */
    size_t vstart, vend; /* value span */
} JMember;

typedef struct {
    size_t start, end; /* inside quotes */
} JString;

static void j_skip(const unsigned char *s, size_t n, size_t *pos, int comments) {
    size_t p = *pos;
    for (;;) {
        while (p < n && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) p++;
        if (comments && p < n && s[p] == '#') {
            while (p < n && s[p] != '\n') p++;
            continue;
        }
        break;
    }
    *pos = p;
}

static void j_string_span(const unsigned char *s, size_t n, size_t *pos) {
    size_t p = *pos;
    if (p >= n || s[p] != '"') fail("invalid JSON: expected string");
    p++;
    while (p < n) {
        unsigned char c = s[p];
        if (c == '"') {
            *pos = p + 1;
            return;
        }
        if (c == '\\') {
            p++;
            if (p >= n) fail("invalid JSON: truncated escape");
            unsigned char e = s[p];
            if (e == 'u') {
                for (int i = 0; i < 4; i++) {
                    p++;
                    if (p >= n || !isxdigit(s[p])) fail("invalid JSON: bad unicode escape");
                }
            } else if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' ||
                       e == 'n' || e == 'r' || e == 't') {
                /* ok */
            } else {
                fail("invalid JSON: bad escape");
            }
            p++;
            continue;
        }
        if (c < 0x20) fail("invalid JSON: control character in string");
        p++;
    }
    fail("invalid JSON: unterminated string");
}

static void j_value(const unsigned char *s, size_t n, size_t *pos, int comments, int depth);

static void j_container(const unsigned char *s, size_t n, size_t *pos, int comments, int depth,
                        int is_object) {
    if (depth > MAX_DEPTH) fail("invalid JSON: nesting too deep");
    size_t p = *pos;
    unsigned char close = is_object ? '}' : ']';
    p++;
    j_skip(s, n, &p, comments);
    if (p < n && s[p] == close) {
        *pos = p + 1;
        return;
    }
    for (;;) {
        j_skip(s, n, &p, comments);
        if (is_object) {
            j_string_span(s, n, &p);
            j_skip(s, n, &p, comments);
            if (p >= n || s[p] != ':') fail("invalid JSON: expected colon");
            p++;
            j_skip(s, n, &p, comments);
        }
        j_value(s, n, &p, comments, depth + 1);
        j_skip(s, n, &p, comments);
        if (p >= n) fail("invalid JSON: truncated container");
        if (s[p] == ',') {
            p++;
            continue;
        }
        if (s[p] == close) {
            *pos = p + 1;
            return;
        }
        fail("invalid JSON: expected separator");
    }
}

static void j_value(const unsigned char *s, size_t n, size_t *pos, int comments, int depth) {
    if (depth > MAX_DEPTH) fail("invalid JSON: nesting too deep");
    size_t p = *pos;
    if (p >= n) fail("invalid JSON: truncated value");
    unsigned char c = s[p];
    if (c == '{') { j_container(s, n, &p, comments, depth, 1); *pos = p; return; }
    if (c == '[') { j_container(s, n, &p, comments, depth, 0); *pos = p; return; }
    if (c == '"') { j_string_span(s, n, &p); *pos = p; return; }
    size_t start = p;
    while (p < n) {
        c = s[p];
        if (c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        p++;
    }
    if (p == start) fail("invalid JSON: empty value");
    *pos = p;
}

static int hexval(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void put_utf8(Buf *b, unsigned long cp) {
    if (cp <= 0x7f) {
        b_addc(b, (unsigned char)cp);
    } else if (cp <= 0x7ff) {
        b_addc(b, (unsigned char)(0xc0 | (cp >> 6)));
        b_addc(b, (unsigned char)(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        b_addc(b, (unsigned char)(0xe0 | (cp >> 12)));
        b_addc(b, (unsigned char)(0x80 | ((cp >> 6) & 0x3f)));
        b_addc(b, (unsigned char)(0x80 | (cp & 0x3f)));
    } else {
        b_addc(b, (unsigned char)(0xf0 | (cp >> 18)));
        b_addc(b, (unsigned char)(0x80 | ((cp >> 12) & 0x3f)));
        b_addc(b, (unsigned char)(0x80 | ((cp >> 6) & 0x3f)));
        b_addc(b, (unsigned char)(0x80 | (cp & 0x3f)));
    }
}

/* Decode a JSON string span (inside quotes). Returns decoded length; fails on
 * embedded NUL or overflow. */
static size_t j_decode(const unsigned char *s, size_t start, size_t end, char *out, size_t cap) {
    Buf b = {0};
    size_t p = start;
    while (p < end) {
        unsigned char c = s[p++];
        if (c != '\\') {
            b_addc(&b, c);
            continue;
        }
        if (p >= end) fail("invalid JSON string");
        unsigned char e = s[p++];
        switch (e) {
            case '"': b_addc(&b, '"'); break;
            case '\\': b_addc(&b, '\\'); break;
            case '/': b_addc(&b, '/'); break;
            case 'b': b_addc(&b, '\b'); break;
            case 'f': b_addc(&b, '\f'); break;
            case 'n': b_addc(&b, '\n'); break;
            case 'r': b_addc(&b, '\r'); break;
            case 't': b_addc(&b, '\t'); break;
            case 'u': {
                if (p + 4 > end) fail("invalid JSON unicode escape");
                unsigned long cp = 0;
                for (int i = 0; i < 4; i++) {
                    int h = hexval(s[p++]);
                    if (h < 0) fail("invalid JSON unicode escape");
                    cp = (cp << 4) | (unsigned long)h;
                }
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (p + 6 > end || s[p] != '\\' || s[p + 1] != 'u') fail("invalid JSON surrogate");
                    p += 2;
                    unsigned long lo = 0;
                    for (int i = 0; i < 4; i++) {
                        int h = hexval(s[p++]);
                        if (h < 0) fail("invalid JSON surrogate");
                        lo = (lo << 4) | (unsigned long)h;
                    }
                    if (lo < 0xdc00 || lo > 0xdfff) fail("invalid JSON surrogate");
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                    fail("invalid JSON surrogate");
                }
                put_utf8(&b, cp);
                break;
            }
            default: fail("invalid JSON escape");
        }
    }
    if (memchr(b.p, 0, b.n)) fail("NUL in JSON string");
    if (b.n >= cap) fail("JSON string too long");
    if (b.n) memcpy(out, b.p, b.n);
    out[b.n] = 0;
    size_t result = b.n;
    free(b.p);
    return result;
}

/* Parse object members. Returns count; fills out up to max (fails if more). */
static int j_members(const unsigned char *s, size_t n, size_t obj_start, int comments,
                     JMember *out, int max, size_t *obj_end) {
    size_t p = obj_start;
    if (p >= n || s[p] != '{') fail("invalid JSON: expected object");
    p++;
    int count = 0;
    j_skip(s, n, &p, comments);
    if (p < n && s[p] == '}') {
        *obj_end = p + 1;
        return 0;
    }
    for (;;) {
        j_skip(s, n, &p, comments);
        size_t ks = p + 1;
        j_string_span(s, n, &p);
        size_t ke = p - 1;
        j_skip(s, n, &p, comments);
        if (p >= n || s[p] != ':') fail("invalid JSON: expected colon");
        p++;
        j_skip(s, n, &p, comments);
        size_t vs = p;
        j_value(s, n, &p, comments, 1);
        size_t ve = p;
        if (count >= max) fail("JSON object has too many members");
        out[count].kstart = ks;
        out[count].kend = ke;
        out[count].vstart = vs;
        out[count].vend = ve;
        count++;
        j_skip(s, n, &p, comments);
        if (p >= n) fail("invalid JSON: truncated object");
        if (s[p] == ',') { p++; continue; }
        if (s[p] == '}') { *obj_end = p + 1; return count; }
        fail("invalid JSON: expected separator");
    }
}

/* Find a unique member key in an object. Returns 1 found, 0 absent; fails on duplicates. */
static int j_find(const unsigned char *s, size_t n, size_t obj_start, int comments,
                  const char *key, size_t *vs, size_t *ve) {
    JMember members[64];
    size_t end;
    int count = j_members(s, n, obj_start, comments, members, 64, &end);
    int found = 0;
    char buf[256];
    for (int i = 0; i < count; i++) {
        size_t kl = j_decode(s, members[i].kstart, members[i].kend, buf, sizeof(buf));
        if (kl == strlen(key) && memcmp(buf, key, kl) == 0) {
            if (found) fail2("duplicate JSON key", key);
            *vs = members[i].vstart;
            *ve = members[i].vend;
            found = 1;
        }
    }
    return found;
}

static void j_expect_string(const unsigned char *s, size_t n, size_t vs, size_t ve,
                            char *out, size_t cap) {
    (void)n;
    if (ve <= vs + 1 || s[vs] != '"' || s[ve - 1] != '"') fail("JSON value is not a string");
    j_decode(s, vs + 1, ve - 1, out, cap);
}

/* Check an array of strings; return 1 if it contains needle. Also reports the
 * insertion point after the last element (or after '[' for an empty array). */
static int j_string_array(const unsigned char *s, size_t n, size_t arr_start, int comments,
                          const char *needle, size_t *insert_at, int *empty) {
    size_t p = arr_start;
    if (p >= n || s[p] != '[') fail("JSON value is not an array");
    p++;
    j_skip(s, n, &p, comments);
    if (p < n && s[p] == ']') {
        *insert_at = p;
        *empty = 1;
        return 0;
    }
    *empty = 0;
    int found = 0;
    char buf[512];
    for (;;) {
        j_skip(s, n, &p, comments);
        size_t vs = p;
        j_value(s, n, &p, comments, 1);
        size_t ve = p;
        if (ve <= vs + 1 || s[vs] != '"' || s[ve - 1] != '"') fail("array element is not a string");
        j_decode(s, vs + 1, ve - 1, buf, sizeof(buf));
        if (strcmp(buf, needle) == 0) found = 1;
        *insert_at = ve;
        j_skip(s, n, &p, comments);
        if (p >= n) fail("truncated JSON array");
        if (s[p] == ',') { p++; continue; }
        if (s[p] == ']') return found;
        fail("invalid JSON array separator");
    }
}

/* ------------------------------------------------------------ JSON edits -- */

typedef struct {
    size_t start, end;
    const char *text;
    size_t tlen;
} Edit;

static int edit_cmp_asc(const void *a, const void *b) {
    const Edit *x = (const Edit *)a;
    const Edit *y = (const Edit *)b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->end < y->end ? -1 : x->end > y->end ? 1 : 0;
}

static void apply_edits(const unsigned char *src, size_t len, Edit *edits, int n, Buf *out) {
    /* Edits must not overlap; an insertion (start==end) at the same offset as
     * another edit is ordered before it. */
    qsort(edits, (size_t)n, sizeof(Edit), edit_cmp_asc);
    size_t cursor = 0;
    for (int i = 0; i < n; i++) {
        if (edits[i].start < cursor || edits[i].start > edits[i].end || edits[i].end > len)
            fail("overlapping edits");
        if (edits[i].start > cursor) b_add(out, src + cursor, edits[i].start - cursor);
        if (edits[i].tlen) b_add(out, edits[i].text, edits[i].tlen);
        cursor = edits[i].end;
    }
    if (cursor < len) b_add(out, src + cursor, len - cursor);
}

/* ---------------------------------------------------------------- unit ---- */

static void unit_patch(const unsigned char *s, size_t n, Buf *out) {
    int comments = 0;
    size_t p = 0;
    j_skip(s, n, &p, comments);
    size_t root = p;
    if (p >= n || s[p] != '{') fail("unit: root is not an object");
    size_t root_end;
    JMember root_members[64];
    int root_count = j_members(s, n, root, comments, root_members, 64, &root_end);
    (void)root_count;
    p = root_end;
    j_skip(s, n, &p, comments);
    if (p != n) fail("unit: trailing data after JSON");

    size_t vs, ve;
    if (!j_find(s, n, root, comments, "mode_operation_mode", &vs, &ve))
        fail("unit: mode_operation_mode missing");
    size_t xs, xe;
    if (!j_find(s, n, vs, comments, "xpan_mode", &xs, &xe))
        fail("unit: mode_operation_mode.xpan_mode missing");
    char xbuf[64];
    j_expect_string(s, n, xs, xe, xbuf, sizeof(xbuf));
    if (!xbuf[0]) fail("unit: empty mode_operation_mode.xpan_mode");

    Edit edits[8];
    int edit_count = 0;
    const char *sections[2] = {"mode_type_list", "universal_mode_type_list"};
    for (int si = 0; si < 2; si++) {
        if (!j_find(s, n, root, comments, sections[si], &vs, &ve)) {
            if (si == 1) continue;
            fail("unit: mode_type_list missing");
        }
        if (s[vs] != '{') fail("unit: mode_type_list is not an object");
        size_t rs, re;
        if (!j_find(s, n, vs, comments, "rear_main", &rs, &re))
            fail("unit: mode_type_list.rear_main missing");
        size_t insert_at = 0;
        int empty = 0;
        int has = j_string_array(s, n, rs, comments, "xpan_mode", &insert_at, &empty);
        if (!has) {
            edits[edit_count].start = insert_at;
            edits[edit_count].end = insert_at;
            if (empty) {
                edits[edit_count].text = "\"xpan_mode\"";
                edits[edit_count].tlen = strlen("\"xpan_mode\"");
            } else {
                edits[edit_count].text = ", \"xpan_mode\"";
                edits[edit_count].tlen = strlen(", \"xpan_mode\"");
            }
            edit_count++;
        }
    }

    if (!j_find(s, n, root, comments, "vendor_tag_type_values", &vs, &ve))
        fail("unit: vendor_tag_type_values missing");
    if (s[vs] != '{') fail("unit: vendor_tag_type_values is not an object");
    if (!j_find(s, n, vs, comments, "com.oplus.xpan.main.picturesize", &xs, &xe))
        fail("unit: com.oplus.xpan.main.picturesize missing");
    char pbuf[64];
    j_expect_string(s, n, xs, xe, pbuf, sizeof(pbuf));
    if (strcmp(pbuf, "4096x1512") != 0) {
        if (strcmp(pbuf, "8192x3724") != 0)
            fail2("unit: unexpected main picturesize", pbuf);
        edits[edit_count].start = xs;
        edits[edit_count].end = xe;
        edits[edit_count].text = "\"4096x1512\"";
        edits[edit_count].tlen = strlen("\"4096x1512\"");
        edit_count++;
    }

    apply_edits(s, n, edits, edit_count, out);

    /* Re-validate the result semantics. */
    size_t q = 0;
    j_skip(out->p, out->n, &q, 0);
    if (q >= out->n || out->p[q] != '{') fail("unit: internal output invalid");
    size_t rs = 0, re = 0;
    if (!j_find(out->p, out->n, q, 0, "mode_operation_mode", &vs, &ve)) fail("unit: internal check failed");
    if (!j_find(out->p, out->n, vs, 0, "xpan_mode", &xs, &xe)) fail("unit: internal check failed");
    j_expect_string(out->p, out->n, xs, xe, xbuf, sizeof(xbuf));
    if (!xbuf[0]) fail("unit: internal check failed");
    if (!j_find(out->p, out->n, q, 0, "mode_type_list", &vs, &ve)) fail("unit: internal check failed");
    if (!j_find(out->p, out->n, vs, 0, "rear_main", &rs, &re)) fail("unit: internal check failed");
    size_t dummy;
    int empty;
    if (!j_string_array(out->p, out->n, rs, 0, "xpan_mode", &dummy, &empty)) fail("unit: xpan_mode not added");
    if (!j_find(out->p, out->n, q, 0, "vendor_tag_type_values", &vs, &ve)) fail("unit: internal check failed");
    if (!j_find(out->p, out->n, vs, 0, "com.oplus.xpan.main.picturesize", &xs, &xe)) fail("unit: internal check failed");
    j_expect_string(out->p, out->n, xs, xe, pbuf, sizeof(pbuf));
    if (strcmp(pbuf, "4096x1512") != 0) fail("unit: picturesize not patched");
}

/* ----------------------------------------------------------- protobuf ---- */

typedef struct {
    uint64_t num;
    uint64_t wt;
    size_t start, end;
    size_t vstart, vend;
    uint64_t val;
} PField;

static int pb_varint(const unsigned char *d, size_t n, size_t *pos, uint64_t *out) {
    uint64_t v = 0;
    size_t p = *pos;
    for (int i = 0; i < 10; i++) {
        if (p >= n) return 0;
        unsigned char b = d[p++];
        if (i == 9 && b > 1) return 0;
        v |= (uint64_t)(b & 0x7f) << (7 * i);
        if (!(b & 0x80)) {
            *pos = p;
            *out = v;
            return 1;
        }
    }
    return 0;
}

static void pb_put_varint(Buf *b, uint64_t v) {
    while (v > 0x7f) {
        b_addc(b, (unsigned char)((v & 0x7f) | 0x80));
        v >>= 7;
    }
    b_addc(b, (unsigned char)v);
}

static void pb_put_bytes_field(Buf *b, uint64_t num, const unsigned char *data, size_t len) {
    pb_put_varint(b, (num << 3) | 2);
    pb_put_varint(b, (uint64_t)len);
    b_add(b, data, len);
}

static int pb_parse(const unsigned char *d, size_t n, PField *out, int max, int *count) {
    size_t p = 0;
    int c = 0;
    while (p < n) {
        if (c >= max) return 0;
        size_t start = p;
        uint64_t tag;
        if (!pb_varint(d, n, &p, &tag)) return 0;
        uint64_t num = tag >> 3, wt = tag & 7;
        if (num == 0 || num >= (1u << 29) || wt > 5 || wt == 4) return 0;
        PField f;
        memset(&f, 0, sizeof(f));
        f.num = num;
        f.wt = wt;
        f.start = start;
        if (wt == 0) {
            f.vstart = p;
            if (!pb_varint(d, n, &p, &f.val)) return 0;
            f.vend = p;
        } else if (wt == 1) {
            if (p + 8 > n) return 0;
            f.vstart = p;
            p += 8;
            f.vend = p;
        } else if (wt == 2) {
            uint64_t len;
            if (!pb_varint(d, n, &p, &len)) return 0;
            if (len > n - p) return 0;
            f.vstart = p;
            p += (size_t)len;
            f.vend = p;
        } else if (wt == 5) {
            if (p + 4 > n) return 0;
            f.vstart = p;
            p += 4;
            f.vend = p;
        } else {
            return 0; /* groups are not used by camera_unit_feature_config.proto */
        }
        f.end = p;
        out[c++] = f;
    }
    *count = c;
    return 1;
}

typedef struct {
    const unsigned char *data;
    size_t len;
} Slice;

static int slice_eq(Slice s, const char *text) {
    size_t n = strlen(text);
    return s.len == n && memcmp(s.data, text, n) == 0;
}

/* Locate a ModeEntry's key (field 1) and value (field 2). */
static int mode_entry_key(const unsigned char *d, size_t n, PField *key, PField *value) {
    PField fields[64];
    int count;
    if (!pb_parse(d, n, fields, 64, &count)) return 0;
    int kc = 0, vc = 0;
    for (int i = 0; i < count; i++) {
        if (fields[i].num == 1) {
            if (fields[i].wt != 2) return 0;
            *key = fields[i];
            kc++;
        } else if (fields[i].num == 2) {
            if (fields[i].wt != 2) return 0;
            *value = fields[i];
            vc++;
        }
    }
    return kc == 1 && vc == 1;
}

static void feature_patch(const unsigned char *d, size_t n, Buf *out) {
    PField *top = (PField *)malloc(sizeof(PField) * 8192);
    if (!top) fail("out of memory");
    int top_count;
    if (!pb_parse(d, n, top, 8192, &top_count)) fail("feature: invalid protobuf wire data");

    Slice *pool = (Slice *)malloc(sizeof(Slice) * 4096);
    if (!pool) fail("out of memory");
    int pool_count = 0;
    int table_index = -1;
    for (int i = 0; i < top_count; i++) {
        if (top[i].num == 1) {
            if (top[i].wt != 2 || pool_count >= 4096) fail("feature: invalid string pool");
            pool[pool_count].data = d + top[i].vstart;
            pool[pool_count].len = top[i].vend - top[i].vstart;
            pool_count++;
        } else if (top[i].num == 2) {
            if (top[i].wt != 2 || table_index >= 0) fail("feature: duplicate camera_feature_table");
            table_index = i;
        }
    }
    if (table_index < 0) fail("feature: camera_feature_table missing");
    PField table = top[table_index];

    PField *entries = (PField *)malloc(sizeof(PField) * 4096);
    if (!entries) fail("out of memory");
    int entry_count;
    const unsigned char *tb = d + table.vstart;
    if (!pb_parse(tb, table.vend - table.vstart, entries, 4096, &entry_count))
        fail("feature: invalid camera_feature_table");

    int photo_idx = -1, xpan_idx = -1, common_idx = -1;
    for (int i = 0; i < entry_count; i++) {
        if (entries[i].num != 1) continue;
        if (entries[i].wt != 2) fail("feature: invalid ModeEntry");
        PField key, value;
        if (!mode_entry_key(tb + entries[i].vstart, entries[i].vend - entries[i].vstart, &key, &value))
            fail("feature: ModeEntry lacks unique key/value");
        Slice ks = {tb + entries[i].vstart + key.vstart, key.vend - key.vstart};
        if (slice_eq(ks, "photo_mode")) {
            if (photo_idx >= 0) fail("feature: duplicate photo_mode");
            photo_idx = i;
        } else if (slice_eq(ks, "xpan_mode")) {
            if (xpan_idx >= 0) fail("feature: duplicate xpan_mode");
            xpan_idx = i;
        } else if (slice_eq(ks, "common")) {
            if (common_idx >= 0) fail("feature: duplicate common");
            common_idx = i;
        }
    }
    if (photo_idx < 0) fail("feature: native photo_mode missing");

    /* Verify native photo_mode has a rear_main camera table (pool index). */
    PField photo_key, photo_value;
    if (!mode_entry_key(tb + entries[photo_idx].vstart, entries[photo_idx].vend - entries[photo_idx].vstart,
                        &photo_key, &photo_value))
        fail("feature: photo_mode malformed");
    PField *cameras = (PField *)malloc(sizeof(PField) * 4096);
    if (!cameras) fail("out of memory");
    int camera_count;
    if (!pb_parse(tb + entries[photo_idx].vstart + photo_value.vstart,
                  photo_value.vend - photo_value.vstart, cameras, 4096, &camera_count))
        fail("feature: photo_mode value malformed");
    int rear_main = 0;
    for (int i = 0; i < camera_count; i++) {
        if (cameras[i].num != 1 || cameras[i].wt != 2) continue;
        PField cf[32];
        int ccount;
        if (!pb_parse(tb + entries[photo_idx].vstart + photo_value.vstart + cameras[i].vstart,
                      cameras[i].vend - cameras[i].vstart, cf, 32, &ccount))
            fail("feature: CameraEntry malformed");
        int keyc = 0;
        uint64_t index = 0;
        for (int j = 0; j < ccount; j++) {
            if (cf[j].num == 1) {
                if (cf[j].wt != 0) fail("feature: CameraEntry key wire type");
                index = cf[j].val;
                keyc++;
            }
        }
        if (keyc != 1) fail("feature: CameraEntry key missing");
        if (index >= (uint64_t)pool_count) fail("feature: CameraEntry pool index out of range");
        if (slice_eq(pool[index], "rear_main")) rear_main = 1;
    }
    if (!rear_main) fail("feature: native photo_mode has no rear_main camera table");

    /* Build the expected xpan_mode entry payload: clone photo_mode, replace key. */
    Buf expected = {0};
    {
        PField *pf = (PField *)malloc(sizeof(PField) * 64);
        if (!pf) fail("out of memory");
        int pcount;
        if (!pb_parse(tb + entries[photo_idx].vstart, entries[photo_idx].vend - entries[photo_idx].vstart,
                      pf, 64, &pcount))
            fail("feature: photo_mode entry malformed");
        int key_fields = 0;
        for (int i = 0; i < pcount; i++) {
            if (pf[i].num == 1) {
                if (pf[i].wt != 2) fail("feature: photo_mode key wire type");
                key_fields++;
                if (key_fields > 1) fail("feature: photo_mode has duplicate key");
                pb_put_bytes_field(&expected, 1, (const unsigned char *)"xpan_mode", 9);
            } else {
                b_add(&expected, tb + entries[photo_idx].vstart + pf[i].start, pf[i].end - pf[i].start);
            }
        }
        if (key_fields != 1) fail("feature: photo_mode key missing");
        free(pf);
    }

    if (xpan_idx >= 0) {
        PField xk, xv;
        if (!mode_entry_key(tb + entries[xpan_idx].vstart, entries[xpan_idx].vend - entries[xpan_idx].vstart,
                            &xk, &xv))
            fail("feature: xpan_mode malformed");
        size_t xlen = entries[xpan_idx].vend - entries[xpan_idx].vstart;
        if (xlen != expected.n || memcmp(tb + entries[xpan_idx].vstart, expected.p, xlen) != 0)
            fail("feature: existing xpan_mode is not the native photo_mode clone");
        b_add(out, d, n);
        free(expected.p);
        free(cameras);
        free(entries);
        free(pool);
        free(top);
        return;
    }

    /* Insert the clone before `common` (or append when common is absent). */
    size_t table_payload_len = table.vend - table.vstart;
    const unsigned char *table_payload = d + table.vstart;
    size_t boundary = table_payload_len;
    if (common_idx >= 0) boundary = entries[common_idx].start;

    Buf new_table = {0};
    b_add(&new_table, table_payload, boundary);
    pb_put_bytes_field(&new_table, 1, expected.p, expected.n);
    b_add(&new_table, table_payload + boundary, table_payload_len - boundary);

    Buf result = {0};
    for (int i = 0; i < top_count; i++) {
        if (i == table_index) {
            pb_put_bytes_field(&result, 2, new_table.p, new_table.n);
        } else {
            b_add(&result, d + top[i].start, top[i].end - top[i].start);
        }
    }
    b_add(out, result.p, result.n);

    free(result.p);
    free(new_table.p);
    free(expected.p);
    free(cameras);
    free(entries);
    free(pool);
    free(top);

    /* Idempotence check: patching the output again must be a no-op. */
    Buf again = {0};
    feature_patch(out->p, out->n, &again);
    if (again.n != out->n || memcmp(again.p, out->p, out->n) != 0)
        fail("feature: internal idempotence check failed");
    free(again.p);
}

/* -------------------------------------------------------------- vendor ---- */

typedef struct {
    const char *name;
    const char *type;
    const char *count;
    const char *value;
} Expected;

static const Expected VENDOR_EXPECTED[] = {
    {"com.oplus.feature.xpan.mode.support", "Byte", "1", "1"},
    {"com.oplus.xpan.main.picturesize", "Int32", "2", "4096x1512"},
    {"com.oplus.xpan.crop.region.main.portrait", "Int32", "4", "780,0,1512,4096"},
    {"com.oplus.xpan.crop.region.main.landscape", "Int32", "4", "0,780,4096,1512"},
    {"com.oplus.xpan.mode.version", "Int32", "1", "3"},
    {"com.oplus.xpan.legacy.ui.style", "Byte", "1", "0"},
};
#define VENDOR_EXPECTED_COUNT ((int)(sizeof(VENDOR_EXPECTED) / sizeof(VENDOR_EXPECTED[0])))

typedef struct {
    int count;
    int index;
    size_t vstart, vend;
    char type[32];
    char countbuf[32];
    char value[256];
} TargetState;

static int is_target(const char *tag) {
    for (int i = 0; i < VENDOR_EXPECTED_COUNT; i++)
        if (strcmp(tag, VENDOR_EXPECTED[i].name) == 0) return i;
    return -1;
}

static void vendor_patch(const unsigned char *s, size_t n, Buf *out) {
    int comments = 1;
    size_t p = 0;
    j_skip(s, n, &p, comments);
    if (p >= n || s[p] != '{') fail("vendor: root is not an object");
    size_t root = p;
    size_t root_end;
    JMember root_members[16];
    j_members(s, n, root, comments, root_members, 16, &root_end);
    p = root_end;
    j_skip(s, n, &p, comments);
    if (p != n) fail("vendor: trailing data after JSON");

    size_t fs, fe;
    if (!j_find(s, n, root, comments, "file_data", &fs, &fe)) fail("vendor: file_data missing");
    if (s[fs] != '[') fail("vendor: file_data is not an array");

    TargetState targets[VENDOR_EXPECTED_COUNT];
    memset(targets, 0, sizeof(targets));
    for (int i = 0; i < VENDOR_EXPECTED_COUNT; i++) targets[i].index = -1;

    size_t q = fs + 1;
    j_skip(s, n, &q, comments);
    size_t close_pos = 0;
    int record_count = 0;
    if (q < n && s[q] == ']') {
        close_pos = q;
    } else {
        for (;;) {
            j_skip(s, n, &q, comments);
            size_t elem_start = q;
            j_value(s, n, &q, comments, 1);
            size_t elem_end = q;
            record_count++;
            if (s[elem_start] != '{') fail("vendor: file_data element is not an object");
            JMember m[16];
            size_t mend;
            int mc = j_members(s, n, elem_start, comments, m, 16, &mend);
            char keybuf[64];
            char tag[256] = "";
            char type[32] = "";
            char countbuf[32] = "";
            char value[256] = "";
            size_t tag_vs = 0, tag_ve = 0;
            int has_tag = 0;
            for (int i = 0; i < mc; i++) {
                j_decode(s, m[i].kstart, m[i].kend, keybuf, sizeof(keybuf));
                if (strcmp(keybuf, "VendorTag") == 0) {
                    if (has_tag) fail("vendor: duplicate VendorTag in record");
                    j_expect_string(s, n, m[i].vstart, m[i].vend, tag, sizeof(tag));
                    tag_vs = m[i].vstart;
                    tag_ve = m[i].vend;
                    has_tag = 1;
                } else if (strcmp(keybuf, "Type") == 0) {
                    j_expect_string(s, n, m[i].vstart, m[i].vend, type, sizeof(type));
                } else if (strcmp(keybuf, "Count") == 0) {
                    j_expect_string(s, n, m[i].vstart, m[i].vend, countbuf, sizeof(countbuf));
                } else if (strcmp(keybuf, "Value") == 0) {
                    j_expect_string(s, n, m[i].vstart, m[i].vend, value, sizeof(value));
                }
            }
            if (!has_tag) fail("vendor: record lacks VendorTag");
            (void)tag_vs; (void)tag_ve;
            int ti = is_target(tag);
            if (ti >= 0) {
                targets[ti].count++;
                if (targets[ti].count == 1) {
                    targets[ti].index = record_count - 1;
                    strcpy(targets[ti].type, type);
                    strcpy(targets[ti].countbuf, countbuf);
                    strcpy(targets[ti].value, value);
                    /* Locate Value span again for editing. */
                    for (int i = 0; i < mc; i++) {
                        j_decode(s, m[i].kstart, m[i].kend, keybuf, sizeof(keybuf));
                        if (strcmp(keybuf, "Value") == 0) {
                            targets[ti].vstart = m[i].vstart;
                            targets[ti].vend = m[i].vend;
                        }
                    }
                }
            }
            j_skip(s, n, &q, comments);
            if (q >= n) fail("vendor: truncated file_data array");
            if (s[q] == ',') { q++; continue; }
            if (s[q] == ']') { close_pos = q; break; }
            fail("vendor: invalid file_data separator");
        }
    }

    Edit edits[8];
    int edit_count = 0;
    int append_count = 0;
    for (int i = 0; i < VENDOR_EXPECTED_COUNT; i++) {
        TargetState *t = &targets[i];
        const Expected *e = &VENDOR_EXPECTED[i];
        if (t->count > 1) fail2("vendor: duplicate target VendorTag", e->name);
        if (t->count == 0) {
            if (i < 2) fail2("vendor: required VendorTag missing", e->name);
            append_count++;
            continue;
        }
        if (strcmp(t->type, e->type) != 0 || strcmp(t->countbuf, e->count) != 0)
            fail2("vendor: unexpected target Type/Count", e->name);
        if (i == 0) {
            if (strcmp(t->value, "0") != 0 && strcmp(t->value, "1") != 0)
                fail2("vendor: unexpected xpan support value", t->value);
            if (strcmp(t->value, "0") == 0) {
                edits[edit_count].start = t->vstart;
                edits[edit_count].end = t->vend;
                edits[edit_count].text = "\"1\"";
                edits[edit_count].tlen = 3;
                edit_count++;
            }
        } else if (i == 1) {
            if (strcmp(t->value, "8192x3724") != 0 && strcmp(t->value, "4096x1512") != 0)
                fail2("vendor: unexpected main picturesize", t->value);
            if (strcmp(t->value, "4096x1512") != 0) {
                edits[edit_count].start = t->vstart;
                edits[edit_count].end = t->vend;
                edits[edit_count].text = "\"4096x1512\"";
                edits[edit_count].tlen = strlen("\"4096x1512\"");
                edit_count++;
            }
        } else {
            if (strcmp(t->value, e->value) != 0)
                fail2("vendor: conflicting existing target value", e->name);
        }
    }

    if (append_count) {
        Buf block = {0};
        int first = 1;
        for (int i = 0; i < VENDOR_EXPECTED_COUNT; i++) {
            if (targets[i].count != 0) continue;
            const Expected *e = &VENDOR_EXPECTED[i];
            if (first && record_count > 0) b_adds(&block, ",\n");
            else if (!first) b_adds(&block, ",\n");
            first = 0;
            b_adds(&block, "{\"VendorTag\": \"");
            b_adds(&block, e->name);
            b_adds(&block, "\", \"Type\": \"");
            b_adds(&block, e->type);
            b_adds(&block, "\", \"Count\": \"");
            b_adds(&block, e->count);
            b_adds(&block, "\", \"Value\": \"");
            b_adds(&block, e->value);
            b_adds(&block, "\"}");
        }
        edits[edit_count].start = close_pos;
        edits[edit_count].end = close_pos;
        edits[edit_count].text = (const char *)block.p;
        edits[edit_count].tlen = block.n;
        edit_count++;
        /* keep block alive until apply_edits finishes */
        apply_edits(s, n, edits, edit_count, out);
        free(block.p);
    } else {
        apply_edits(s, n, edits, edit_count, out);
    }

    /* Re-validate: all target values must now match. */
    size_t rp = 0;
    j_skip(out->p, out->n, &rp, 1);
    if (rp >= out->n || out->p[rp] != '{') fail("vendor: internal output invalid");
    if (!j_find(out->p, out->n, rp, 1, "file_data", &fs, &fe)) fail("vendor: internal check failed");
    int seen[VENDOR_EXPECTED_COUNT];
    memset(seen, 0, sizeof(seen));
    size_t rq = fs + 1;
    for (;;) {
        j_skip(out->p, out->n, &rq, 1);
        if (rq < out->n && out->p[rq] == ']') break;
        size_t es = rq;
        j_value(out->p, out->n, &rq, 1, 1);
        JMember m[16];
        size_t mend;
        int mc = j_members(out->p, out->n, es, 1, m, 16, &mend);
        char kb[64], tag[256] = "", val[256] = "";
        for (int i = 0; i < mc; i++) {
            j_decode(out->p, m[i].kstart, m[i].kend, kb, sizeof(kb));
            if (strcmp(kb, "VendorTag") == 0) j_expect_string(out->p, out->n, m[i].vstart, m[i].vend, tag, sizeof(tag));
            else if (strcmp(kb, "Value") == 0) j_expect_string(out->p, out->n, m[i].vstart, m[i].vend, val, sizeof(val));
        }
        int ti = is_target(tag);
        if (ti >= 0) {
            seen[ti]++;
            if (strcmp(val, VENDOR_EXPECTED[ti].value) != 0) fail("vendor: internal target value mismatch");
        }
        j_skip(out->p, out->n, &rq, 1);
        if (rq < out->n && out->p[rq] == ',') { rq++; continue; }
        if (rq < out->n && out->p[rq] == ']') break;
        fail("vendor: internal output invalid");
    }
    for (int i = 0; i < VENDOR_EXPECTED_COUNT; i++)
        if (seen[i] != 1) fail("vendor: internal target count mismatch");
}

/* ---------------------------------------------------------------- main ---- */

static int run_patch(const char *kind, const char *in_path, const char *out_path) {
    size_t len = 0;
    unsigned char *data = read_file(in_path, &len);
    if (len == 0) fail("empty input");
    Buf out = {0};
    if (strcmp(kind, "unit") == 0) {
        unit_patch(data, len, &out);
    } else if (strcmp(kind, "feature") == 0) {
        feature_patch(data, len, &out);
    } else if (strcmp(kind, "vendor") == 0) {
        vendor_patch(data, len, &out);
    } else {
        fail("unknown subcommand (expected unit|feature|vendor)");
    }
    if (out.n == 0) fail("empty output");
    write_file(out_path, out.p, out.n);
    free(out.p);
    free(data);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s unit|feature|vendor <stock> <out>\n", argc > 0 ? argv[0] : "xpan-patch");
        return 2;
    }
    return run_patch(argv[1], argv[2], argv[3]);
}
