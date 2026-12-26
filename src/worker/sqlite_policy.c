#include "private.h"
#include "sqlite_policy.h"
#define SQLITE_CORE
#define SQLITE_VEC_STATIC
#include "sqlite-vec.h"
#include <string.h>

enum { kImageLimit = 16 * 1024 * 1024, kMaxWaitMs = 2000, kProgressInterval = 1000 };

int workerlet_tjs_set_sqlite_deadline(TJSRuntime* rt, uint64_t (*deadline)(void*), void* opaque) {
    if (!rt || !deadline || rt->workerlet_sqlite.deadline) {
        return -1;
    }
    rt->workerlet_sqlite.deadline = deadline;
    rt->workerlet_sqlite.opaque = opaque;
    return 0;
}

// Connections can outlive the request that opened them. Never retain a call or token here.
static uint64_t deadline_ns(TJSRuntime* rt) {
    return rt->workerlet_sqlite.deadline(rt->workerlet_sqlite.opaque);
}

static int expired(void* opaque) {
    const uint64_t end = deadline_ns(opaque);
    return end && uv_hrtime() >= end;
}

int workerlet_sqlite_expired(TJSRuntime* rt) {
    return !rt || !rt->workerlet_sqlite.deadline || expired(rt);
}

static int busy(void* opaque, int attempts) {
    // Keep each retry bounded even when the caller has no request deadline.
    const unsigned interval = 5;
    if ((unsigned)attempts >= kMaxWaitMs / interval) {
        return 0;
    }
    const uint64_t end = deadline_ns(opaque);
    unsigned wait = interval;
    if (end) {
        const uint64_t now = uv_hrtime();
        if (now >= end) {
            return 0;
        }
        const uint64_t remaining = 1 + (end - now - 1) / 1000000;
        if (remaining < wait) {
            wait = (unsigned)remaining;
        }
    }
    if (!wait) {
        return 0;
    }
    uv_sleep(wait);
    return !expired(opaque);
}

static int authorize(void* opaque, int action, const char* name, const char* value,
                     const char* schema, const char* source) {
    (void)opaque;
    (void)schema;
    (void)source;
    // ATTACH (including VACUUM INTO) bypasses the path check at open. Ordinary
    // VACUUM internally attaches a temporary database with an empty filename.
    if (action == SQLITE_ATTACH && (!name || name[0])) {
        return SQLITE_DENY;
    }
    if (action == SQLITE_PRAGMA && value && name) {
        // SQLite accepts case-insensitive prefixes such as "mem" for MEMORY.
        if (!sqlite3_stricmp(name, "journal_mode") && *value &&
            !sqlite3_strnicmp(value, "memory", (int)strlen(value))) {
            return SQLITE_DENY;
        }
        static const char* const settings[] = {
            "cache_size",
            "default_cache_size",
            "mmap_size",
            "busy_timeout",
            "temp_store",
            "temp_store_directory",
            "data_store_directory",
            "writable_schema",
            "trusted_schema",
            "soft_heap_limit",
            "hard_heap_limit",
            "threads",
            "page_size",
        };
        for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
            if (!sqlite3_stricmp(name, settings[i])) {
                return SQLITE_DENY;
            }
        }
    }
    return SQLITE_OK;
}

static int restore_image(sqlite3* db, const uint8_t* bytes, size_t length) {
    if (length > kImageLimit) {
        return SQLITE_TOOBIG;
    }
    if (length < 512 || memcmp(bytes, "SQLite format 3", 16) || bytes[18] != 1 || bytes[19] != 1) {
        return SQLITE_NOTADB;
    }
    unsigned page_size = (unsigned)bytes[16] * 256 + bytes[17];
    if (page_size == 1) {
        page_size = 65536;
    }
    if (page_size < 512 || (page_size & (page_size - 1)) || length % page_size) {
        return SQLITE_NOTADB;
    }
    unsigned char* owned = sqlite3_malloc64(length);
    if (!owned) {
        return SQLITE_NOMEM;
    }
    memcpy(owned, bytes, length);
    // SQLite frees the copy even on failure. Only a new :memory: handle can reach here.
    return sqlite3_deserialize(db, "main", owned, length, length,
                               SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE);
}

static void release_connection(void* opaque) {
    TJSRuntime* rt = opaque;
    --rt->workerlet_sqlite.connections;
}

int workerlet_sqlite_configure(TJSRuntime* rt, sqlite3* db, const uint8_t* image, size_t length) {
    if (!rt || !rt->workerlet_sqlite.deadline) {
        return SQLITE_MISUSE;
    }
    if (rt->workerlet_sqlite.connections >= 16) {
        return SQLITE_FULL;
    }
    // SQLite owns the slot until actual close, including deferred close_v2.
    // set_clientdata invokes the destructor on allocation failure as well.
    ++rt->workerlet_sqlite.connections;
    int slot = sqlite3_set_clientdata(db, "workerlet.connection", rt, release_connection);
    if (slot != SQLITE_OK) {
        return slot;
    }
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, kImageLimit);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 1024 * 1024);
    sqlite3_limit(db, SQLITE_LIMIT_EXPR_DEPTH, 256);
    sqlite3_progress_handler(db, kProgressInterval, expired, rt);
    int rc = sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, NULL);
    if (rc == SQLITE_OK) {
        rc = sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
    }
    if (rc == SQLITE_OK && image) {
        rc = restore_image(db, image, length);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_busy_handler(db, busy, rt);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_exec(db, "PRAGMA cache_size=-2000; PRAGMA mmap_size=0;", NULL, NULL, NULL);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_vec_init(db, NULL, NULL);
    }
    if (rc == SQLITE_OK) {
        rc = workerlet_sqlite_register_bigram(db);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_set_authorizer(db, authorize, NULL);
    }
    return rc;
}

JSValue workerlet_sqlite_serialize(JSContext* ctx, sqlite3* db) {
    sqlite3_int64 size = 0;
    // Pin the read snapshot across the size check and the actual allocation.
    int rc = sqlite3_exec(db, "SAVEPOINT workerlet_image", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        return JS_ThrowPlainError(ctx, "Cannot start SQLite snapshot");
    }
    unsigned char* bytes = sqlite3_serialize(db, "main", &size, SQLITE_SERIALIZE_NOCOPY);
    const int borrowed = bytes != NULL;
    if (!bytes && size > 0 && size <= kImageLimit) {
        bytes = sqlite3_serialize(db, "main", &size, 0);
    }
    JSValue result;
    if (size > kImageLimit) {
        result = JS_ThrowRangeError(ctx, "SQLite image exceeds 16 MiB");
    } else if (!bytes || size <= 0) {
        result = JS_ThrowPlainError(ctx, "Cannot serialize SQLite database");
    } else {
        result = JS_NewUint8ArrayCopy(ctx, bytes, (size_t)size);
    }
    if (!borrowed) {
        sqlite3_free(bytes);
    }
    // Keep deadline checks out of savepoint cleanup, including the recovery attempt.
    TJSRuntime* rt = TJS_GetRuntime(ctx);
    sqlite3_progress_handler(db, 0, NULL, NULL);
    rc = sqlite3_exec(db, "RELEASE workerlet_image", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        (void)sqlite3_exec(db, "ROLLBACK TO workerlet_image; RELEASE workerlet_image", NULL, NULL,
                           NULL);
    }
    sqlite3_progress_handler(db, kProgressInterval, expired, rt);
    if (rc != SQLITE_OK && !JS_IsException(result)) {
        JS_FreeValue(ctx, result);
        return JS_ThrowPlainError(ctx, "Cannot release SQLite snapshot");
    }
    return result;
}
