#pragma once

#include "tjs.h"
#include <sqlite3.h>

int capsid_sqlite_expired(TJSRuntime* runtime);
int capsid_sqlite_configure(TJSRuntime* runtime, sqlite3* db, const uint8_t* image, size_t length);
JSValue capsid_sqlite_serialize(JSContext* ctx, sqlite3* db);
int capsid_sqlite_register_bigram(sqlite3* db);
