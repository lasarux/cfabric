/* Differential smoke test for a CFabric-built SQLite amalgamation.
 *
 * Kept deliberately dependency-free and deterministic: the test harness
 * builds this against both sqlite3.o (CFabric) and sqlite3.c (clang) and
 * requires byte-identical output. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sqlite3.h"

static int sum_rows(void *ud, int n, char **vals, char **names) {
    (void)names;
    int *sum = (int *)ud;
    if (n == 2 && vals[0] && vals[1]) *sum += atoi(vals[0]) * 1000 + atoi(vals[1]);
    return 0;
}

static int check_ok(void *ud, int n, char **vals, char **names) {
    (void)names;
    int *ok = (int *)ud;
    if (n >= 1 && vals[0] && strcmp(vals[0], "ok") == 0) *ok = 1;
    return 0;
}

int main(void) {
    sqlite3 *db = 0;
    char *err = 0;
    printf("version=%s\n", sqlite3_libversion());

    if (sqlite3_open(":memory:", &db) != SQLITE_OK) { printf("open failed\n"); return 1; }
    if (sqlite3_exec(db, "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);", 0, 0, &err) != SQLITE_OK) {
        printf("create failed: %s\n", err ? err : "?");
        return 1;
    }

    sqlite3_stmt *ins = 0;
    if (sqlite3_prepare_v2(db, "INSERT INTO t(a,b) VALUES(?1,?2);", -1, &ins, 0) != SQLITE_OK) {
        printf("prepare failed\n");
        return 1;
    }
    for (int i = 0; i < 100; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "row-%03d", i);
        sqlite3_bind_int(ins, 1, i);
        sqlite3_bind_text(ins, 2, buf, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(ins) != SQLITE_DONE) { printf("insert failed at %d\n", i); return 1; }
        sqlite3_reset(ins);
    }
    sqlite3_finalize(ins);

    int sum = 0;
    if (sqlite3_exec(db, "SELECT a,b FROM t ORDER BY a;", sum_rows, &sum, &err) != SQLITE_OK) {
        printf("select failed: %s\n", err ? err : "?");
        return 1;
    }
    printf("sum=%d\n", sum);

    /* Transaction rollback must not leave the row behind. */
    sqlite3_exec(db, "BEGIN; INSERT INTO t(a,b) VALUES(1000,'rollback'); ROLLBACK;", 0, 0, 0);
    sqlite3_stmt *cnt = 0;
    sqlite3_prepare_v2(db, "SELECT count(*) FROM t;", -1, &cnt, 0);
    sqlite3_step(cnt);
    printf("count-after-rollback=%d\n", sqlite3_column_int(cnt, 0));
    sqlite3_finalize(cnt);

    /* Constraint error path. */
    int rc = sqlite3_exec(db, "INSERT INTO t(a,b) VALUES(0,'dup');", 0, 0, 0);
    printf("constraint=%s\n", rc == SQLITE_CONSTRAINT ? "caught" : "missed");

    /* Blob round-trip. */
    sqlite3_exec(db, "CREATE TABLE b(x BLOB);", 0, 0, 0);
    unsigned char blob[8] = {0,1,2,3,4,5,6,7};
    sqlite3_stmt *bs = 0;
    sqlite3_prepare_v2(db, "INSERT INTO b VALUES(?1);", -1, &bs, 0);
    sqlite3_bind_blob(bs, 1, blob, sizeof(blob), SQLITE_TRANSIENT);
    sqlite3_step(bs);
    sqlite3_finalize(bs);
    sqlite3_prepare_v2(db, "SELECT x FROM b;", -1, &bs, 0);
    sqlite3_step(bs);
    const unsigned char *got = (const unsigned char *)sqlite3_column_blob(bs, 0);
    int n = sqlite3_column_bytes(bs, 0);
    printf("blob=%d:", n);
    for (int i = 0; i < n; i++) printf("%02x", got[i]);
    printf("\n");
    sqlite3_finalize(bs);
    sqlite3_close(db);

    /* File-backed database: create, close, reopen, integrity check, delete. */
    remove("smoke-test.db");
    if (sqlite3_open("smoke-test.db", &db) != SQLITE_OK) { printf("file open failed\n"); return 1; }
    sqlite3_exec(db, "CREATE TABLE f(v TEXT); INSERT INTO f VALUES('persisted');", 0, 0, 0);
    sqlite3_close(db);
    if (sqlite3_open("smoke-test.db", &db) != SQLITE_OK) { printf("reopen failed\n"); return 1; }
    sqlite3_prepare_v2(db, "SELECT v FROM f;", -1, &cnt, 0);
    int ok = (sqlite3_step(cnt) == SQLITE_ROW);
    printf("reopen=%s\n", ok ? (const char *)sqlite3_column_text(cnt, 0) : "FAIL");
    sqlite3_finalize(cnt);
    int integrity = 0;
    sqlite3_exec(db, "PRAGMA integrity_check;", check_ok, &integrity, 0);
    printf("integrity=%s\n", integrity ? "ok" : "FAIL");
    sqlite3_close(db);
    remove("smoke-test.db");
    remove("smoke-test.db-journal");
    printf("done\n");
    return 0;
}
