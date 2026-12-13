/*
 * Schema logging (DESIGN.md, "Schema changes"):
 *  - ledger_exec(sql) runs DDL and appends a SCHEMA entry with the statement and the diff;
 *  - an authorizer refuses DDL on main that doesn't come through ledger_exec;
 *  - schema_check() (called by ledger_append) logs changes made where neither applied.
 *
 * _ledger_schema mirrors main.sqlite_schema (without the ledger's own objects) as of the last
 * logged change; the diff is between it and sqlite_schema.
 */
#include <string.h>

#include "codec.h"
#include "ledger_int.h"
SQLITE_EXTENSION_INIT3

static int failf(char **err, int rc, const char *msg) {
    *err = sqlite3_mprintf("ledger: %s", msg);
    return rc;
}

/* main.sqlite_schema without the ledger's objects and SQLite's internal ones. */
#define CURRENT_SCHEMA                                                                             \
    "SELECT type, name, tbl_name, rootpage, sql FROM main.sqlite_schema "                          \
    "WHERE name NOT LIKE '\\_ledger%' ESCAPE '\\' AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\'"

/* Changed objects, ordered by name then type. A table that disappears and one that appears
 * with the same root page is a rename. */
static const char DIFF_SQL[] =
    "WITH now AS (" CURRENT_SCHEMA "), was AS (SELECT * FROM main._ledger_schema), "
    "gone AS (SELECT * FROM was WHERE NOT EXISTS "
    "  (SELECT 1 FROM now WHERE now.type = was.type AND now.name = was.name)), "
    "new AS (SELECT * FROM now WHERE NOT EXISTS "
    "  (SELECT 1 FROM was WHERE was.type = now.type AND was.name = now.name)), "
    "ren AS (SELECT g.name AS old_name, n.name AS name, g.sql AS old_sql, n.sql AS new_sql "
    "  FROM gone g JOIN new n ON g.type = 'table' AND n.type = 'table' "
    "  AND g.rootpage > 0 AND g.rootpage = n.rootpage) "
    "SELECT * FROM ("
    "  SELECT w.type, w.name, w.sql AS old_sql, n.sql AS new_sql, NULL AS old_name "
    "    FROM was w JOIN now n USING (type, name) WHERE w.sql IS NOT n.sql "
    "  UNION ALL SELECT 'table', name, old_sql, new_sql, old_name FROM ren "
    "  UNION ALL SELECT type, name, sql, NULL, NULL FROM gone "
    "    WHERE NOT (type = 'table' AND name IN (SELECT old_name FROM ren)) "
    "  UNION ALL SELECT type, name, NULL, sql, NULL FROM new "
    "    WHERE NOT (type = 'table' AND name IN (SELECT name FROM ren))"
    ") ORDER BY name, type";

int schema_save_version(ledger *L) {
    return ledger_write(L,
                        "INSERT OR REPLACE INTO main._ledger_meta(key, value) "
                        "SELECT 'schema_version', schema_version FROM main.pragma_schema_version",
                        0, NULL, NULL, NULL);
}

static int copy_schema_item(sqlite3_stmt *st, codec_schema_item *it) {
    const char **fields[] = {&it->type, &it->name, &it->old_sql, &it->new_sql, &it->old_name};
    memset(it, 0, sizeof *it);
    for (int i = 0; i < 5; i++) {
        if (sqlite3_column_type(st, i) != SQLITE_NULL) {
            const unsigned char *s = sqlite3_column_text(st, i);
            *fields[i] = s ? sqlite3_mprintf("%s", s) : NULL;
            if (!*fields[i])
                return SQLITE_NOMEM;
        }
    }
    return SQLITE_OK;
}

int schema_sync(ledger *L, const char *stmt, int log, char **err) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(L->db, DIFF_SQL, -1, &st, NULL);
    if (rc != SQLITE_OK)
        return failf(err, rc, sqlite3_errmsg(L->db));
    codec_schema_item *items = NULL;
    size_t n = 0, cap = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (n == cap) {
            cap = cap ? 2 * cap : 8;
            codec_schema_item *p = sqlite3_realloc64(items, sizeof *p * cap);
            if (!p) {
                rc = SQLITE_NOMEM;
                break;
            }
            items = p;
        }
        rc = copy_schema_item(st, &items[n++]);
        if (rc != SQLITE_OK)
            break;
    }
    sqlite3_finalize(st);
    rc = rc == SQLITE_DONE ? SQLITE_OK : rc;

    /* Tables tracked now or before follow renames, and claim each new name; a dropped one is
     * marked dropped. A name another table has claimed can't be taken. */
    for (size_t i = 0; rc == SQLITE_OK && i < n; i++) {
        const codec_schema_item *it = &items[i];
        if (strcmp(it->type, "table") != 0)
            continue;
        char *sql = NULL;
        if (it->old_name) {
            sqlite3_stmt *q;
            char *taken = sqlite3_mprintf(
                "SELECT 1 FROM main._ledger_names n, main._ledger_tables t WHERE n.name = %Q "
                "AND t.active >= 0 AND t.name = %Q AND n.tbl <> t.tbl",
                it->name, it->old_name);
            rc = taken ? sqlite3_prepare_v2(L->db, taken, -1, &q, NULL) : SQLITE_NOMEM;
            sqlite3_free(taken);
            if (rc != SQLITE_OK)
                break;
            int clash = sqlite3_step(q) == SQLITE_ROW;
            sqlite3_finalize(q);
            if (clash) {
                *err = sqlite3_mprintf("ledger: %s was the name of another tracked table; a name "
                                       "stays with its table",
                                       it->name);
                rc = SQLITE_CONSTRAINT;
                break;
            }
            sql = sqlite3_mprintf(
                "UPDATE main._ledger_tables SET name = %Q WHERE active >= 0 AND name = %Q;"
                "INSERT OR IGNORE INTO main._ledger_names(name, tbl) SELECT name, tbl "
                "FROM main._ledger_tables WHERE active >= 0 AND name = %Q",
                it->name, it->old_name, it->name);
        } else if (!it->new_sql) {
            sql = sqlite3_mprintf(
                "UPDATE main._ledger_tables SET active = -1 WHERE active >= 0 AND name = %Q",
                it->name);
        } else {
            continue;
        }
        L->writing++;
        rc = sql ? sqlite3_exec(L->db, sql, NULL, NULL, NULL) : SQLITE_NOMEM;
        L->writing--;
        sqlite3_free(sql);
    }
    if (rc == SQLITE_OK && log && n) {
        size_t len = codec_schema(stmt, items, n, NULL, 0);
        uint8_t *e = len ? sqlite3_malloc64(len) : NULL;
        if (!e) {
            rc = SQLITE_NOMEM;
        } else {
            codec_schema(stmt, items, n, e, len);
            L->syncing++;
            rc = ledger_append(L, e, len, NULL, err);
            L->syncing--;
            sqlite3_free(e);
        }
    }
    if (rc == SQLITE_OK)
        rc = ledger_write(L, "DELETE FROM main._ledger_schema", 0, NULL, NULL, NULL);
    if (rc == SQLITE_OK)
        rc =
            ledger_write(L, "INSERT INTO main._ledger_schema " CURRENT_SCHEMA, 0, NULL, NULL, NULL);
    /* Triggers made for an older table would log the wrong columns. Remake them, unless
     * called from a trigger (DDL isn't safe there): then refuse the write. */
    if (rc == SQLITE_OK)
        rc = track_stale(L, L->ddl != 0, err);
    if (rc == SQLITE_OK)
        rc = schema_save_version(L);

    for (size_t i = 0; i < n; i++) {
        sqlite3_free((void *)items[i].type);
        sqlite3_free((void *)items[i].name);
        sqlite3_free((void *)items[i].old_sql);
        sqlite3_free((void *)items[i].new_sql);
        sqlite3_free((void *)items[i].old_name);
    }
    sqlite3_free(items);
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, sqlite3_errmsg(L->db));
    return rc;
}

int schema_check(ledger *L, char **err) {
    if (L->ddl || L->syncing)
        return SQLITE_OK; /* the caller syncs when it is done */
    sqlite3_stmt *st;
    int rc =
        sqlite3_prepare_v2(L->db,
                           "SELECT (SELECT schema_version FROM main.pragma_schema_version) IS NOT "
                           "(SELECT value FROM main._ledger_meta WHERE key = 'schema_version')",
                           -1, &st, NULL);
    if (rc != SQLITE_OK)
        return SQLITE_OK; /* no ledger: ledger_append reports that */
    int changed = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return changed ? schema_sync(L, NULL, 1, err) : SQLITE_OK;
}

/* ---- Authorizer ---- */

static int is_ddl(int code) {
    switch (code) {
    case SQLITE_CREATE_TEMP_INDEX:
    case SQLITE_CREATE_TEMP_TABLE:
    case SQLITE_CREATE_TEMP_TRIGGER:
    case SQLITE_CREATE_TEMP_VIEW:
    case SQLITE_DROP_TEMP_INDEX:
    case SQLITE_DROP_TEMP_TABLE:
    case SQLITE_DROP_TEMP_TRIGGER:
    case SQLITE_DROP_TEMP_VIEW:
    case SQLITE_CREATE_INDEX:
    case SQLITE_CREATE_TABLE:
    case SQLITE_CREATE_TRIGGER:
    case SQLITE_CREATE_VIEW:
    case SQLITE_CREATE_VTABLE:
    case SQLITE_DROP_INDEX:
    case SQLITE_DROP_TABLE:
    case SQLITE_DROP_TRIGGER:
    case SQLITE_DROP_VIEW:
    case SQLITE_DROP_VTABLE:
    case SQLITE_ALTER_TABLE:
        return 1;
    default:
        return 0;
    }
}

static int ledger_name(const char *s) { return s && !sqlite3_strnicmp(s, "_ledger", 7); }

static int tracking_trigger_name(const char *name) {
    if (!name || sqlite3_strnicmp(name, "_ledger_", 8))
        return 0;
    const char *id = name + 8, *p = id;
    while (*p >= '0' && *p <= '9')
        p++;
    return p > id && (!sqlite3_stricmp(p, "_insert") || !sqlite3_stricmp(p, "_update") ||
                      !sqlite3_stricmp(p, "_delete"));
}

/* SQLite keeps one authorizer per connection: an application that sets its own replaces
 * this one, and then schema_check() is what logs its DDL. */
static int authorize(void *p, int code, const char *x, const char *y, const char *db,
                     const char *trigger) {
    ledger *L = p;
    if (code == SQLITE_FUNCTION && y && !sqlite3_stricmp(y, "_ledger_append") &&
        !tracking_trigger_name(trigger))
        return SQLITE_DENY;
    if (code == SQLITE_PRAGMA && x && y && !sqlite3_stricmp(x, "recursive_triggers") &&
        sqlite3_stricmp(y, "on") && sqlite3_stricmp(y, "true") && sqlite3_stricmp(y, "yes") &&
        strcmp(y, "1") != 0)
        return SQLITE_DENY;
    if (is_ddl(code) && L->ddl != LEDGER_DDL_INTERNAL &&
        (ledger_name(code == SQLITE_ALTER_TABLE ? NULL : x) || ledger_name(y)))
        return SQLITE_DENY;
    if (L->ddl == LEDGER_DDL_USER) { /* statements run by ledger_exec */
        if (code == SQLITE_TRANSACTION || code == SQLITE_SAVEPOINT || code == SQLITE_ATTACH ||
            code == SQLITE_DETACH)
            return SQLITE_DENY;
        if (!is_ddl(code))
            return SQLITE_OK;
        L->saw_ddl = 1;
        if (code == SQLITE_DROP_TABLE && x && db && !strcmp(db, "main")) {
            char *d = sqlite3_mprintf("%z%s\n", L->dropped, x);
            L->dropped = d;
            if (!d)
                return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    if (L->ddl || !L->inited || !is_ddl(code))
        return SQLITE_OK;
    const char *schema = code == SQLITE_ALTER_TABLE ? x : db;
    return schema && !strcmp(schema, "main") ? SQLITE_DENY : SQLITE_OK;
}

/* ---- ledger_exec ---- */

static int ledger_tables_count(sqlite3 *db) {
    sqlite3_stmt *st;
    int n = -1;
    if (sqlite3_prepare_v2(db,
                           "SELECT count(*) FROM main.sqlite_schema WHERE type IN ('table', "
                           "'view') AND name LIKE '\\_ledger%' ESCAPE '\\'",
                           -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW)
            n = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    return n;
}

/* A table tracked now or before, dropped and made again by one ledger_exec, would look
 * unchanged to schema_sync: refuse that. */
static int remade(ledger *L, char **err) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(
        L->db,
        "SELECT 1 FROM main.sqlite_schema s, main._ledger_tables t WHERE s.type = 'table' AND "
        "s.name = ?1 COLLATE NOCASE AND t.name = ?1 COLLATE NOCASE AND t.active >= 0",
        -1, &st, NULL);
    for (char *p = L->dropped, *nl = NULL; rc == SQLITE_OK && p; p = nl + 1) {
        nl = strchr(p, '\n');
        if (!nl)
            break;
        sqlite3_bind_text(st, 1, p, (int)(nl - p), SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            *err = sqlite3_mprintf("ledger: %.*s is dropped and made again in one ledger_exec; "
                                   "drop it in a call of its own",
                                   (int)(nl - p), p);
            rc = SQLITE_CONSTRAINT;
        }
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    return rc;
}

/* Runs the caller's statements: schema changes, and statements that only read. */
static int run_user_sql(ledger *L, const char *sql, char **err) {
    int rc = SQLITE_OK;
    L->ddl = LEDGER_DDL_USER;
    while (rc == SQLITE_OK && sql && *sql) {
        sqlite3_stmt *st = NULL;
        L->saw_ddl = 0;
        rc = sqlite3_prepare_v2(L->db, sql, -1, &st, &sql);
        if (rc != SQLITE_OK) {
            *err = sqlite3_mprintf("ledger: %s (ledger_exec runs schema changes only, not "
                                   "transaction control, ATTACH, or changes to _ledger objects)",
                                   sqlite3_errmsg(L->db));
            break;
        }
        if (!st)
            continue; /* whitespace or a comment */
        if (!L->saw_ddl && !sqlite3_stmt_readonly(st)) {
            sqlite3_finalize(st);
            rc = failf(err, SQLITE_ERROR,
                       "ledger_exec runs schema changes only; run other statements directly");
            break;
        }
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            ;
        rc = rc == SQLITE_DONE ? SQLITE_OK : rc;
        if (rc != SQLITE_OK)
            failf(err, rc, sqlite3_errmsg(L->db));
        sqlite3_finalize(st);
    }
    L->ddl = LEDGER_DDL_INTERNAL;
    return rc;
}

static void fn_exec(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    ledger *L = sqlite3_user_data(ctx);
    const char *sql = (const char *)sqlite3_value_text(argv[0]);
    char *err = NULL;
    if (!sql) {
        ledger_result_error(ctx, SQLITE_MISUSE, sqlite3_mprintf("ledger: statement is NULL"));
        return;
    }
    if (L->ddl) {
        ledger_result_error(ctx, SQLITE_MISUSE,
                            sqlite3_mprintf("ledger: ledger_exec can't run inside ledger_exec"));
        return;
    }
    int rc = ledger_config(L, &err);
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, err);
        return;
    }
    L->ddl = LEDGER_DDL_INTERNAL;
    rc = sqlite3_exec(L->db, "SAVEPOINT ledger_exec", NULL, NULL, &err);
    if (rc == SQLITE_OK) {
        int owned = ledger_tables_count(L->db);
        rc = schema_sync(L, NULL, 1, &err); /* first log anything made elsewhere */
        /* Tracking triggers name every column, so ALTER TABLE ... DROP COLUMN would fail
         * on them: drop them all now, and make them again for the new schema afterwards. */
        if (rc == SQLITE_OK)
            rc = track_triggers(L, 0, &err);
        if (rc == SQLITE_OK)
            rc = run_user_sql(L, sql, &err);
        if (rc == SQLITE_OK)
            rc = remade(L, &err);
        if (rc == SQLITE_OK && ledger_tables_count(L->db) != owned)
            rc = failf(&err, SQLITE_ERROR, "names starting with _ledger are reserved");
        if (rc == SQLITE_OK)
            rc = schema_sync(L, sql, 1, &err);
        if (rc == SQLITE_OK)
            rc = track_triggers(L, 1, &err);
        if (rc == SQLITE_OK)
            rc = schema_save_version(L);
        if (rc != SQLITE_OK && !err)
            failf(&err, rc, sqlite3_errmsg(L->db));
        if (rc == SQLITE_OK)
            rc = sqlite3_exec(L->db, "RELEASE ledger_exec", NULL, NULL, &err);
        if (rc != SQLITE_OK)
            sqlite3_exec(L->db, "ROLLBACK TO ledger_exec; RELEASE ledger_exec", NULL, NULL, NULL);
    }
    L->ddl = 0;
    sqlite3_free(L->dropped);
    L->dropped = NULL;
    if (rc != SQLITE_OK)
        ledger_result_error(ctx, rc, err);
    else
        sqlite3_result_int(ctx, 1);
}

int schema_register(sqlite3 *db, ledger *L) {
    char *err = NULL;
    ledger_config(L, &err); /* sets L->inited if this database already has a ledger */
    sqlite3_free(err);
    int rc = sqlite3_set_authorizer(db, authorize, L);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_exec", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_exec, NULL, NULL);
    return rc;
}
