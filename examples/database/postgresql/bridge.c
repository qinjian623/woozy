#include <libpq-fe.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// The test runner uses a private directory as the Unix socket directory.
// Never select a server via an inherited host address or service definition.
PGconn *example_connect(void) {
    char host[108];
    if (!getcwd(host, sizeof host) || getenv("PGHOSTADDR") || getenv("PGSERVICE"))
        return NULL;
    const char *keys[] = {"host", "port", "user", "dbname", "connect_timeout",
                          "passfile", NULL};
    const char *values[] = {host, "5432", "woozy_test", "postgres", "2",
                            ".empty.pgpass", NULL};
    return PQconnectdbParams(keys, values, 0);
}

PGresult *example_add(PGconn *db, int a, int b) {
    char left[16], right[16];
    snprintf(left, sizeof left, "%d", a);
    snprintf(right, sizeof right, "%d", b);
    const char *params[] = {left, right};
    return PQexecParams(db, "SELECT $1::integer + $2::integer", 2,
                        NULL, params, NULL, NULL, 0);
}
