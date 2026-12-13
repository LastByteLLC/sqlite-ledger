/*
 * SQL test runner: test_sql <extension> <file.sql>...
 *
 * Each file runs in a fresh in-memory database with the extension loaded. Statements
 * run in order. Every row a statement returns must have 1 in its first column, so
 * tests are written as `SELECT <condition>;`. A statement preceded by a
 * `-- error: <text>` comment must fail with a message containing <text>.
 */
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (s && fread(s, 1, (size_t)n, f) == (size_t)n)
        s[n] = 0;
    else {
        free(s);
        s = NULL;
    }
    fclose(f);
    return s;
}

/* Skips whitespace and comments from p, noting an `-- error:` directive. Returns the
 * start of the next statement and updates *line. */
static const char *skip(const char *p, int *line, char *expect, size_t cap) {
    expect[0] = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            *line += *p++ == '\n';
        if (p[0] != '-' || p[1] != '-')
            return p;
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > 9 && !strncmp(p, "-- error:", 9)) {
            const char *t = p + 9;
            while (*t == ' ')
                t++;
            size_t n = len - (size_t)(t - p);
            n = n < cap - 1 ? n : cap - 1;
            memcpy(expect, t, n);
            expect[n] = 0;
        }
        p += len;
    }
}

static int run_file(const char *ext, const char *path) {
    char *sql = slurp(path);
    if (!sql) {
        fprintf(stderr, "%s: can't read\n", path);
        return 1;
    }
    sqlite3 *db;
    char *err = NULL;
    int fails = 0, count = 0, line = 1;
    sqlite3_open(":memory:", &db);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    if (sqlite3_load_extension(db, ext, "sqlite3_ledger_init", &err) != SQLITE_OK) {
        fprintf(stderr, "%s: can't load %s: %s\n", path, ext, err);
        sqlite3_free(err);
        sqlite3_close(db);
        free(sql);
        return 1;
    }

    char expect[256];
    const char *p = sql;
    for (;;) {
        p = skip(p, &line, expect, sizeof expect);
        if (!*p)
            break;
        int at = line;
        const char *tail;
        sqlite3_stmt *st = NULL;
        int rc = sqlite3_prepare_v2(db, p, -1, &st, &tail);
        if (rc != SQLITE_OK) { /* the tail is unreliable then: skip to the end of the line */
            const char *end = strstr(p, ";\n");
            tail = end ? end + 2 : p + strlen(p);
        }
        for (const char *q = p; q < tail; q++)
            line += *q == '\n';
        p = tail;
        count++;
        while (rc == SQLITE_OK && st) {
            if ((rc = sqlite3_step(st)) != SQLITE_ROW)
                break;
            rc = SQLITE_OK;
            if (!expect[0] && (sqlite3_column_type(st, 0) != SQLITE_INTEGER ||
                               sqlite3_column_int64(st, 0) != 1)) {
                fprintf(stderr, "%s:%d: expected 1, got %s\n", path, at,
                        sqlite3_column_text(st, 0) ? (const char *)sqlite3_column_text(st, 0)
                                                   : "NULL");
                fails++;
            }
        }
        int ok = rc == SQLITE_OK || rc == SQLITE_DONE;
        const char *msg = sqlite3_errmsg(db);
        if (expect[0] && ok) {
            fprintf(stderr, "%s:%d: expected error containing \"%s\", but it succeeded\n", path, at,
                    expect);
            fails++;
        } else if (expect[0] && !strstr(msg, expect)) {
            fprintf(stderr, "%s:%d: expected error containing \"%s\", got \"%s\"\n", path, at,
                    expect, msg);
            fails++;
        } else if (!expect[0] && !ok) {
            fprintf(stderr, "%s:%d: %s\n", path, at, msg);
            fails++;
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    free(sql);
    if (!fails)
        printf("ok - %s (%d statements)\n", path, count);
    return fails != 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <extension> <file.sql>...\n", argv[0]);
        return 2;
    }
    /* Keeps the library loaded between files: reloading it trips ASan's odr check. */
    sqlite3 *keep;
    sqlite3_open(":memory:", &keep);
    sqlite3_db_config(keep, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    sqlite3_load_extension(keep, argv[1], "sqlite3_ledger_init", NULL);
    int fails = 0;
    for (int k = 2; k < argc; k++)
        fails += run_file(argv[1], argv[k]);
    sqlite3_close(keep);
    return fails != 0;
}
