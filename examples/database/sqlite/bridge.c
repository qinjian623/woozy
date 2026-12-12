// SQLite's output pointers and SQL text stay on the C side. Values are bound
// by the Woozy caller, never interpolated into the SQL.
#include <sqlite3.h>
#include <stddef.h>

static sqlite3 *open_database(const char *name) {
    sqlite3 *db = NULL;
    if (sqlite3_open(name, &db) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    return db;
}

sqlite3 *example_open(void) {
    return open_database(":memory:");
}

sqlite3 *example_open_store(void) {
    return open_database("reservations.sqlite3");
}

int example_initialize(sqlite3 *db) {
    if (!db) return SQLITE_CANTOPEN;
    return sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS item (id INTEGER PRIMARY KEY)",
                        NULL, NULL, NULL);
}

int example_begin(sqlite3 *db) {
    return sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
}

int example_rollback(sqlite3 *db) {
    return sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
}

static sqlite3_stmt *prepare(sqlite3 *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;
    return stmt;
}

sqlite3_stmt *example_insert(sqlite3 *db) {
    return prepare(db, "INSERT INTO item(id) VALUES (?1)");
}

sqlite3_stmt *example_count(sqlite3 *db) {
    return prepare(db, "SELECT count(*) FROM item WHERE id = ?1");
}

sqlite3_stmt *example_delete(sqlite3 *db) {
    return prepare(db, "DELETE FROM item WHERE id = ?1");
}

int example_bind(sqlite3_stmt *stmt, int value) {
    return stmt ? sqlite3_bind_int(stmt, 1, value) : SQLITE_ERROR;
}

void example_finalize(void *stmt) {
    sqlite3_finalize(stmt);
}

// In this single-connection example SQLITE_BUSY means a statement leaked.
static int close_result = -1;

void example_close(void *db) {
    close_result = sqlite3_close(db);
}

int example_close_result(void) {
    return close_result;
}
