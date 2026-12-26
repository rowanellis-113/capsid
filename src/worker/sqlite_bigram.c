#include "sqlite_policy.h"
#include "cutils.h"

// Split CJK runs into overlapping pairs. Delegate other spans to FTS5's
// unicode61 tokenizer so Latin case folding and word boundaries stay intact.
typedef struct {
    fts5_tokenizer unicode;
    Fts5Tokenizer* instance;
} Bigram;

typedef int (*Emit)(void*, int, const char*, int, int, int);
typedef struct {
    Emit emit;
    void* context;
    int offset;
} Span;

static int emit_span(void* opaque, int flags, const char* text, int n, int start, int end) {
    Span* span = opaque;
    return span->emit(span->context, flags, text, n, span->offset + start, span->offset + end);
}

static int create_bigram(void* opaque, const char** args, int count, Fts5Tokenizer** out) {
    fts5_api* api = opaque;
    Bigram* t = sqlite3_malloc(sizeof(*t));
    if (!t) {
        return SQLITE_NOMEM;
    }
    void* context = NULL;
    int rc = api->xFindTokenizer(api, "unicode61", &context, &t->unicode);
    if (rc == SQLITE_OK) {
        rc = t->unicode.xCreate(context, args, count, &t->instance);
    }
    if (rc != SQLITE_OK) {
        sqlite3_free(t);
        return rc;
    }
    *out = (Fts5Tokenizer*)t;
    return SQLITE_OK;
}

static void delete_bigram(Fts5Tokenizer* tokenizer) {
    Bigram* t = (Bigram*)tokenizer;
    t->unicode.xDelete(t->instance);
    sqlite3_free(t);
}

static int is_cjk(uint32_t c) {
    return (c >= 0x3040 && c <= 0x30ff) || (c >= 0x3400 && c <= 0x4dbf) ||
           (c >= 0x4e00 && c <= 0x9fff) || (c >= 0xac00 && c <= 0xd7a3) ||
           (c >= 0xf900 && c <= 0xfaff) || (c >= 0x20000 && c <= 0x2fa1f) ||
           (c >= 0x30000 && c <= 0x323af);
}

static int tokenize_bigram(Fts5Tokenizer* tokenizer, void* context, int flags, const char* text,
                           int n, Emit emit) {
    Bigram* t = (Bigram*)tokenizer;
    Span span = {emit, context, 0};
    const uint8_t* base = (const uint8_t*)text;
    int previous = -1;
    int single = 0;
    for (int i = 0; i < n;) {
        const uint8_t* next;
        const uint32_t cp = utf8_decode_len(base + i, n - i, &next);
        const int end = (int)(next - base);
        int rc = SQLITE_OK;
        if (is_cjk(cp)) {
            if (previous >= 0) {
                rc = emit(context, 0, text + previous, end - previous, previous, end);
            } else if (span.offset < i) {
                rc = t->unicode.xTokenize(t->instance, &span, flags, text + span.offset,
                                          i - span.offset, emit_span);
            }
            single = previous < 0;
            previous = i;
            span.offset = end;
        } else if (previous >= 0) {
            if (single) {
                rc = emit(context, 0, text + previous, i - previous, previous, i);
            }
            previous = -1;
        }
        if (rc != SQLITE_OK) {
            return rc;
        }
        i = end;
    }
    if (previous >= 0 && single) {
        return emit(context, 0, text + previous, n - previous, previous, n);
    }
    if (span.offset < n) {
        return t->unicode.xTokenize(t->instance, &span, flags, text + span.offset, n - span.offset,
                                    emit_span);
    }
    return SQLITE_OK;
}

int workerlet_sqlite_register_bigram(sqlite3* db) {
    fts5_api* api = NULL;
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT fts5(?1)", -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_pointer(stmt, 1, &api, "fts5_api_ptr", NULL);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW || !api) {
        return rc == SQLITE_ROW ? SQLITE_ERROR : rc;
    }
    fts5_tokenizer methods = {create_bigram, delete_bigram, tokenize_bigram};
    return api->xCreateTokenizer(api, "cjk_bigram", api, &methods, NULL);
}
