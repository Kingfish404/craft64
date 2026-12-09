#include "sqlite3.h"
#include <stdio.h>

static int row(void *unused, int n, char **values, char **names) {
    (void)unused;
    (void)names;
    for (int i = 0; i < n; ++i)
        printf("%s%s", i ? "|" : "", values[i] ? values[i] : "NULL");
    return puts("") < 0;
}

int main(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK)
        return 1;
    const char *sql =
        "CREATE TABLE site(id INTEGER PRIMARY KEY, name TEXT);"
        "CREATE TABLE sample(site INTEGER, v REAL);"
        "BEGIN; INSERT INTO site VALUES(0,'delta'),(1,'ridge'),(2,'lake'),(3,'field');"
        "WITH RECURSIVE seq(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM seq WHERE i<192)"
        " INSERT INTO sample SELECT i%4,(i*13%97)/8.0 FROM seq;"
        "CREATE INDEX by_site ON sample(site); COMMIT;"
        "BEGIN; DELETE FROM sample WHERE site=2; INSERT INTO site VALUES(4,'extra'); ROLLBACK;"
        "SELECT name,count(*),printf('%.4f',avg(v)),printf('%.3f',sum(v))"
        " FROM sample JOIN site ON site.id=sample.site GROUP BY site.id ORDER BY name;"
        "SELECT count(*),(SELECT count(*) FROM site) FROM sample;";
    int rc = sqlite3_exec(db, sql, row, NULL, NULL);
    if (rc != SQLITE_OK)
        fprintf(stderr, "%s\n", sqlite3_errmsg(db));
    return sqlite3_close(db) != SQLITE_OK || rc != SQLITE_OK;
}
