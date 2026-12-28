#include <cwist/net/graphql/graphql.h>
#include <cwist/core/sstring/sstring.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CWIST_TEST_WRAP
static int fail_add = -1;
static int fail_replace;
cJSON_bool __real_cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item);
cJSON_bool __wrap_cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item) {
    if (fail_add == 0) return 0;
    if (fail_add > 0) fail_add--;
    return __real_cJSON_AddItemToObject(object, string, item);
}
cJSON_bool __real_cJSON_ReplaceItemViaPointer(cJSON *const parent, cJSON *const item,
                                              cJSON *replacement);
cJSON_bool __wrap_cJSON_ReplaceItemViaPointer(cJSON *const parent, cJSON *const item,
                                              cJSON *replacement) {
    if (fail_replace) return 0;
    return __real_cJSON_ReplaceItemViaPointer(parent, item, replacement);
}
static int fail_assign;
static int fail_assign_len;
cwist_error_t __real_cwist_sstring_assign(cwist_sstring *str, const char *data);
cwist_error_t __wrap_cwist_sstring_assign(cwist_sstring *str, const char *data) {
    if (fail_assign) return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign(str, data);
}
cwist_error_t __real_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len);
cwist_error_t __wrap_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (fail_assign_len) return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign_len(str, data, len);
}
#endif

static int query_count;
static int mutation_count;
static char last_name[128];

static cJSON *hello_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)variables;
    (void)ctx;
    query_count++;
    const char *name = "world";
    if (args) {
        cJSON *name_arg = cJSON_GetObjectItemCaseSensitive(args, "name");
        if (!name_arg) name_arg = args->child;
        if (name_arg && cJSON_IsString(name_arg)) {
            name = name_arg->valuestring;
        }
    }
    snprintf(last_name, sizeof(last_name), "%s", name);
    char buf[128];
    snprintf(buf, sizeof(buf), "hello %s", name);
    return cJSON_CreateString(buf);
}

static cJSON *create_user_mutation(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)variables;
    (void)ctx;
    mutation_count++;
    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "id", 42);
    if (args) {
        cJSON *name = cJSON_GetObjectItemCaseSensitive(args, "name");
        if (name && cJSON_IsString(name)) {
            cJSON_AddStringToObject(res, "name", name->valuestring);
        }
    }
    return res;
}

static cJSON *secret_user_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cJSON *u = cJSON_CreateObject();
    cJSON_AddNumberToObject(u, "id", 7);
    cJSON_AddStringToObject(u, "password_hash", "SECRET");
    cJSON *friends = cJSON_CreateArray();
    for (int i = 0; i < 2; i++) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddNumberToObject(f, "id", 100 + i);
        cJSON_AddStringToObject(f, "password_hash", "FRIEND-SECRET");
        cJSON_AddItemToArray(friends, f);
    }
    cJSON_AddItemToArray(friends, cJSON_CreateNull());
    cJSON_AddItemToObject(u, "friends", friends);
    cJSON_AddNullToObject(u, "manager");
    return u;
}

static int root_id_calls;
static cJSON *root_id_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    root_id_calls++;
    return cJSON_CreateString("ROOT-ID");
}

static cJSON *echo_n_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)variables;
    (void)ctx;
    cJSON *n = args ? cJSON_GetObjectItemCaseSensitive(args, "n") : NULL;
    return n ? cJSON_Duplicate(n, true) : cJSON_CreateNull();
}

/* Run @p query (a GraphQL document, JSON-escaped by the caller) and return
 * the response text; the caller frees it with cwist_sstring_destroy(). */
static cwist_sstring *run_query(cwist_graphql_schema_t *schema, const char *query) {
    cJSON *request = cJSON_CreateObject();
    assert(request != NULL);
    cJSON_AddStringToObject(request, "query", query);
    char *raw = cJSON_PrintUnformatted(request);
    assert(raw != NULL);
    cwist_sstring *out = NULL;
    assert(cwist_graphql_execute(schema, raw, &out).error.err_i16 == 0);
    free(raw);
    cJSON_Delete(request);
    assert(out != NULL);
    return out;
}

static cwist_sstring *run_operation(cwist_graphql_schema_t *schema, const char *query,
                                    const char *operation_name) {
    cJSON *request = cJSON_CreateObject();
    assert(request != NULL);
    cJSON_AddStringToObject(request, "query", query);
    if (operation_name) cJSON_AddStringToObject(request, "operationName", operation_name);
    char *raw = cJSON_PrintUnformatted(request);
    assert(raw != NULL);
    cwist_sstring *out = NULL;
    assert(cwist_graphql_execute(schema, raw, &out).error.err_i16 == 0);
    free(raw);
    cJSON_Delete(request);
    assert(out != NULL);
    return out;
}

/* #953, #954: nested selections return only the selected fields, read from
 * the parent value, never from a same-named root resolver. */
static void test_nested_selection(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(cwist_graphql_add_query(schema, "user", secret_user_resolver, NULL));
    assert(cwist_graphql_add_query(schema, "id", root_id_resolver, NULL));

    cwist_sstring *out = run_query(schema, "{ user { id } }");
    assert(strcmp(out->data, "{\"data\":{\"user\":{\"id\":7}}}") == 0);
    assert(root_id_calls == 0);
    cwist_sstring_destroy(out);

    out = run_query(schema, "{ user { uid: id friends { id } manager { id } } }");
    assert(strcmp(out->data, "{\"data\":{\"user\":{\"uid\":7,\"friends\":[{\"id\":100},"
                             "{\"id\":101},null],\"manager\":null}}}") == 0);
    assert(!strstr(out->data, "SECRET"));
    cwist_sstring_destroy(out);

    /* Root fields still resolve at the root. */
    out = run_query(schema, "{ id }");
    assert(strstr(out->data, "\"id\":\"ROOT-ID\""));
    assert(root_id_calls == 1);
    cwist_sstring_destroy(out);
    cwist_graphql_schema_destroy(schema);
}

/* #965: number arguments follow the GraphQL IntValue/FloatValue grammar. */
static void test_number_arguments(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(cwist_graphql_add_query(schema, "echo", echo_n_resolver, NULL));
    static const struct {
        const char *arg;
        const char *expect;
    } ok[] = {{"0", "\"echo\":0"},         {"-12", "\"echo\":-12"},   {"1.5", "\"echo\":1.5"},
              {"-0.25e2", "\"echo\":-25"}, {"1E+3", "\"echo\":1000"}, {"2e-1", "\"echo\":0.2"}};
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        char q[64];
        snprintf(q, sizeof(q), "{ echo(n: %s) }", ok[i].arg);
        cwist_sstring *out = run_query(schema, q);
        assert(strstr(out->data, ok[i].expect));
        assert(!strstr(out->data, "errors"));
        cwist_sstring_destroy(out);
    }
    static const char *const bad[] = {"0x1F", "012", "1e999", "-",     "1.",
                                      ".5",   "1e",  "-inf",  "1.2.3", "1abc"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char q[64];
        snprintf(q, sizeof(q), "{ echo(n: %s) }", bad[i]);
        cwist_sstring *out = run_query(schema, q);
        assert(strstr(out->data, "\"errors\""));
        assert(!strstr(out->data, "\"echo\":"));
        cwist_sstring_destroy(out);
    }
    cwist_graphql_schema_destroy(schema);
}

static void test_variable_defaults_and_comments(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(cwist_graphql_add_query(schema, "greet", hello_resolver, NULL));
    assert(cwist_graphql_add_query(schema, "user", secret_user_resolver, NULL));

    cwist_sstring *out = run_query(schema, "query Q($x: Input = {a: 1}) { greet }");
    assert(strstr(out->data, "\"greet\":\"hello world\""));
    assert(!strstr(out->data, "errors"));
    cwist_sstring_destroy(out);

    out = run_query(schema, "{ user { friends { # a comment with } braces\n id } } }");
    assert(strstr(out->data, "\"id\":100") && strstr(out->data, "\"id\":101"));
    assert(!strstr(out->data, "errors"));
    cwist_sstring_destroy(out);
    cwist_graphql_schema_destroy(schema);
}

static void test_request_validation_and_operation_selection(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(cwist_graphql_add_query(schema, "greet", hello_resolver, NULL));
    cwist_sstring *out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet }\"} trailing", &out)
               .error.err_i16 != 0);
    assert(out == NULL);

    out = run_operation(schema, "{ greet(name: \"first\", name: \"second\") }", NULL);
    assert(strstr(out->data, "Duplicate argument name"));
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet }\",\"variables\":[]}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "GraphQL variables must be an object"));
    cwist_sstring_destroy(out);

    static const char document[] =
        "query First { greet(name: \"first\") } query Second { greet(name: \"second\") }";
    out = run_operation(schema, document, "Second");
    assert(strstr(out->data, "hello second"));
    assert(!strstr(out->data, "hello first"));
    cwist_sstring_destroy(out);
    out = run_operation(schema, document, NULL);
    assert(strstr(out->data, "operationName is required"));
    cwist_sstring_destroy(out);
    out = run_operation(schema, document, "Third");
    assert(strstr(out->data, "Unknown or duplicate operationName"));
    cwist_sstring_destroy(out);
    /* The selected operation need not be the last thing in the document:
     * another operation, whitespace or a comment may follow it. */
    out = run_operation(schema, document, "First");
    assert(strstr(out->data, "hello first"));
    assert(!strstr(out->data, "hello second"));
    assert(!strstr(out->data, "errors"));
    cwist_sstring_destroy(out);
    static const char *const trailing_ignored[] = {
        "{ greet }\n",
        "query { greet } ",
        "{ greet } # done",
        "{ greet },",
    };
    for (size_t i = 0; i < sizeof(trailing_ignored) / sizeof(trailing_ignored[0]); i++) {
        out = run_operation(schema, trailing_ignored[i], NULL);
        assert(strstr(out->data, "\"greet\":\"hello world\""));
        assert(!strstr(out->data, "errors"));
        cwist_sstring_destroy(out);
    }

    out = NULL;
    assert(cwist_graphql_execute(schema,
                                 "{\"query\":\"query One { greet } query Two { greet }\","
                                 "\"operationName\":2}",
                                 &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "GraphQL operationName must be a string"));
    cwist_sstring_destroy(out);
    cwist_graphql_schema_destroy(schema);
}

#ifdef CWIST_TEST_WRAP
static void test_graphql_allocation_failures(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(cwist_graphql_add_query(schema, "greet", hello_resolver, NULL));
    cwist_sstring *out = NULL;
    fail_add = 1;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet }\"}", &out).error.err_i16 != 0);
    fail_add = -1;
    assert(out == NULL);

    fail_add = 2;
    out = run_operation(schema, "{ greet(name: \"alice\") }", NULL);
    fail_add = -1;
    assert(strstr(out->data, "Internal memory error inserting argument"));
    cwist_sstring_destroy(out);

    fail_add = 2;
    out = run_operation(schema, "{ greet }", NULL);
    fail_add = -1;
    assert(strstr(out->data, "Internal memory error merging selection"));
    cwist_sstring_destroy(out);

    fail_replace = 1;
    out = run_operation(schema, "{ greet greet }", NULL);
    fail_replace = 0;
    assert(strstr(out->data, "Internal memory error merging selection"));
    cwist_sstring_destroy(out);
    cwist_graphql_schema_destroy(schema);
}

static void test_output_allocation_failures(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(cwist_graphql_add_query(schema, "greet", hello_resolver, NULL));
    cwist_sstring *out = NULL;
    fail_assign = 1;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet }\"}", &out).error.err_i16 != 0);
    fail_assign = 0;
    assert(out == NULL);

    cwist_http_request *req = cwist_http_request_create();
    req->method = CWIST_HTTP_POST;
    cwist_sstring_assign(req->body, "{\"query\":\"{ greet }\"}");
    cwist_http_response *res = cwist_http_response_create();
    fail_assign_len = 1;
    cwist_graphql_serve(schema, req, res);
    fail_assign_len = 0;
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_graphql_schema_destroy(schema);
}
#endif

static cJSON *gql_nested_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "a", 1);
    cJSON_AddNumberToObject(obj, "b", 2);
    return obj;
}

static void test_graphql_budgets(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(schema != NULL);
    assert(cwist_graphql_add_query(schema, "item", gql_nested_resolver, NULL));

    /* Per-field argument count limit (> 64). */
    char arg_query[2048];
    size_t pos = (size_t)snprintf(arg_query, sizeof(arg_query), "{\"query\":\"{ item(");
    for (int i = 0; i < 66; i++) {
        pos += (size_t)snprintf(arg_query + pos, sizeof(arg_query) - pos, "%sa%d:%d",
                                i ? "," : "", i, i);
    }
    snprintf(arg_query + pos, sizeof(arg_query) - pos, ") { a } }\"}");
    cwist_sstring *out = NULL;
    assert(cwist_graphql_execute(schema, arg_query, &out).error.err_i16 == 0);
    assert(out && strstr(out->data, "Argument count limit exceeded"));
    cwist_sstring_destroy(out);

    /* Query-wide total field budget (> 256 across 4 aliases x 70 inner fields). */
    char *field_query = malloc(8192);
    assert(field_query != NULL);
    pos = (size_t)snprintf(field_query, 8192, "{\"query\":\"{ ");
    for (int g = 0; g < 4; g++) {
        pos += (size_t)snprintf(field_query + pos, 8192 - pos, "g%d: item { ", g);
        for (int i = 0; i < 70; i++) {
            pos += (size_t)snprintf(field_query + pos, 8192 - pos, "f%d: a ", i);
        }
        pos += (size_t)snprintf(field_query + pos, 8192 - pos, "} ");
    }
    snprintf(field_query + pos, 8192 - pos, "}\"}");
    out = NULL;
    assert(cwist_graphql_execute(schema, field_query, &out).error.err_i16 == 0);
    assert(out && strstr(out->data, "Total field count limit exceeded"));
    cwist_sstring_destroy(out);
    free(field_query);

    cwist_graphql_schema_destroy(schema);
    puts("GraphQL budget limits: OK");
}

static int dir_resolver_calls;
static cJSON *echo_args_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)variables;
    (void)ctx;
    dir_resolver_calls++;
    return args ? cJSON_Duplicate(args, true) : cJSON_CreateObject();
}

static cJSON *typed_profile_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "__typename", "UserProfile");
    cJSON_AddStringToObject(obj, "handle", "alice");
    cJSON *meta = cJSON_CreateObject();
    cJSON_AddNumberToObject(meta, "score", 99);
    cJSON_AddItemToObject(obj, "meta", meta);
    return obj;
}

static void test_graphql_literals_directives_and_typename(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(schema != NULL);
    assert(cwist_graphql_add_query(schema, "echo", echo_args_resolver, NULL));
    assert(cwist_graphql_add_query(schema, "profile", typed_profile_resolver, NULL));
    assert(cwist_graphql_add_mutation(schema, "echo", echo_args_resolver, NULL));

    /* 1. Input object literals, list literals, and enum literals in arguments. */
    cwist_sstring *out = run_query(
        schema,
        "{ echo(status: ACTIVE, tags: [1, \"a\", true, null, PENDING], "
        "filter: { role: ADMIN, ids: [10, 20], nested: { ok: false } }) }");
    assert(!strstr(out->data, "\"errors\""));
    assert(strstr(out->data, "\"status\":\"ACTIVE\""));
    assert(strstr(out->data, "\"tags\":[1,\"a\",true,null,\"PENDING\"]"));
    assert(strstr(out->data, "\"role\":\"ADMIN\""));
    assert(strstr(out->data, "\"ids\":[10,20]"));
    assert(strstr(out->data, "\"ok\":false"));
    cwist_sstring_destroy(out);

    /* Variables inside list and input object literals. */
    out = NULL;
    assert(cwist_graphql_execute(
               schema,
               "{\"query\":\"{ echo(filter: { name: $n, list: [$x, ACTIVE] }) }\","
               "\"variables\":{\"n\":\"bob\",\"x\":7}}",
               &out)
               .error.err_i16 == 0);
    assert(!strstr(out->data, "\"errors\""));
    assert(strstr(out->data, "\"name\":\"bob\""));
    assert(strstr(out->data, "\"list\":[7,\"ACTIVE\"]"));
    cwist_sstring_destroy(out);

    /* Duplicate field in input object and recursion depth cap. */
    out = run_query(schema, "{ echo(f: { a: 1, a: 2 }) }");
    assert(strstr(out->data, "Duplicate input object field"));
    cwist_sstring_destroy(out);

    out = run_query(schema, "{ echo(f: [[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]) }");
    assert(strstr(out->data, "nesting depth exceeds maximum"));
    cwist_sstring_destroy(out);

    /* 2. @include and @skip directives with literals and $var references. */
    dir_resolver_calls = 0;
    out = NULL;
    assert(cwist_graphql_execute(
               schema,
               "{\"query\":\"{ a: echo(v: 1) @include(if: true) "
               "b: echo(v: 2) @include(if: false) "
               "c: echo(v: 3) @skip(if: true) "
               "d: echo(v: 4) @skip(if: false) "
               "e: echo(v: 5) @include(if: $yes) @skip(if: $no) "
               "f: echo(v: 6) @include(if: $yes) @skip(if: $yes) "
               "g: profile @skip(if: true) { handle } }\","
               "\"variables\":{\"yes\":true,\"no\":false}}",
               &out)
               .error.err_i16 == 0);
    assert(!strstr(out->data, "\"errors\""));
    assert(strstr(out->data, "\"a\":{\"v\":1}"));
    assert(!strstr(out->data, "\"b\":"));
    assert(!strstr(out->data, "\"c\":"));
    assert(strstr(out->data, "\"d\":{\"v\":4}"));
    assert(strstr(out->data, "\"e\":{\"v\":5}"));
    assert(!strstr(out->data, "\"f\":"));
    assert(!strstr(out->data, "\"g\":"));
    /* Only a, d, e executed (skipped fields must not invoke resolvers). */
    assert(dir_resolver_calls == 3);
    cwist_sstring_destroy(out);

    /* Non-boolean directive arg and unknown directive are rejected. */
    out = run_query(schema, "{ echo @include(if: \"yes\") }");
    assert(strstr(out->data, "\"errors\""));
    cwist_sstring_destroy(out);

    out = run_query(schema, "{ echo @bogus(if: true) }");
    assert(strstr(out->data, "Unsupported directive"));
    cwist_sstring_destroy(out);

    /* 3. __typename introspection on root Query, root Mutation, and sub-objects. */
    out = run_query(schema, "{ __typename rootKind: __typename profile { __typename handle meta { __typename score } } }");
    assert(!strstr(out->data, "\"errors\""));
    assert(strstr(out->data, "\"__typename\":\"Query\""));
    assert(strstr(out->data, "\"rootKind\":\"Query\""));
    assert(strstr(out->data, "\"profile\":{\"__typename\":\"UserProfile\",\"handle\":\"alice\","
                             "\"meta\":{\"__typename\":\"Object\",\"score\":99}}"));
    cwist_sstring_destroy(out);

    out = run_query(schema, "mutation { __typename }");
    assert(!strstr(out->data, "\"errors\""));
    assert(strcmp(out->data, "{\"data\":{\"__typename\":\"Mutation\"}}") == 0);
    cwist_sstring_destroy(out);

    out = run_query(schema, "{ __typename { nested } }");
    assert(strstr(out->data, "Selection set cannot be applied to a scalar value"));
    cwist_sstring_destroy(out);

    cwist_graphql_schema_destroy(schema);
    puts("GraphQL literals, directives, and __typename: OK");
}

static int pass1_mutation_calls;
static cJSON *pass1_mutation_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    pass1_mutation_calls++;
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    return res;
}

static void test_alias_collision_and_pass1_var_budget(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(schema != NULL);
    assert(cwist_graphql_add_query(schema, "user", secret_user_resolver, NULL));
    assert(cwist_graphql_add_mutation(schema, "bump", pass1_mutation_resolver, NULL));

    /* Conflicting aliases on backing object members must preserve the alias key. */
    cwist_sstring *out = run_query(schema, "{ user { x: password_hash x: id } }");
    assert(!strstr(out->data, "\"errors\""));
    assert(strcmp(out->data, "{\"data\":{\"user\":{\"x\":7}}}") == 0);
    cwist_sstring_destroy(out);

    out = run_query(schema, "{ user { x: id x: password_hash } }");
    assert(!strstr(out->data, "\"errors\""));
    assert(strcmp(out->data, "{\"data\":{\"user\":{\"x\":\"SECRET\"}}}") == 0);
    cwist_sstring_destroy(out);

    /* Multi-use variable expansion exceeding CWIST_GRAPHQL_MAX_DUP_NODES (8192)
     * must be rejected in Pass 1 before any mutation resolver runs. */
    cJSON *req = cJSON_CreateObject();
    cJSON *vars = cJSON_CreateObject();
    cJSON *big = cJSON_CreateArray();
    assert(req != NULL && vars != NULL && big != NULL);
    for (int i = 0; i < 3500; i++) {
        assert(cJSON_AddItemToArray(big, cJSON_CreateNumber(i)));
    }
    assert(cJSON_AddItemToObject(vars, "big", big));
    assert(cJSON_AddStringToObject(
        req, "query",
        "mutation { a: bump(p: $big) { ok } b: bump(p: $big) { ok } c: bump(p: $big) { ok } }"));
    assert(cJSON_AddItemToObject(req, "variables", vars));
    char *req_json = cJSON_PrintUnformatted(req);
    assert(req_json != NULL);

    pass1_mutation_calls = 0;
    out = NULL;
    assert(cwist_graphql_execute(schema, req_json, &out).error.err_i16 == 0);
    assert(out != NULL);
    assert(strstr(out->data, "Variable expansion exceeds maximum allowed complexity"));
    assert(pass1_mutation_calls == 0);

    cwist_sstring_destroy(out);
    cJSON_free(req_json);

    /* Descendants inside @skip/@include disabled subtrees must not exhaust Pass-1 dup_budget
     * when included siblings execute normally, while syntax errors inside still fail. */
    assert(cJSON_ReplaceItemInObjectCaseSensitive(
        req, "query",
        cJSON_CreateString("{ __typename "
                           "a: user @skip(if: true) { x: id(p: $big) y: id(p: $big) } "
                           "b: user @include(if: false) { x: id(p: $big) y: id(p: $big) } }")));
    req_json = cJSON_PrintUnformatted(req);
    assert(req_json != NULL);
    out = NULL;
    assert(cwist_graphql_execute(schema, req_json, &out).error.err_i16 == 0);
    assert(out != NULL && !strstr(out->data, "\"errors\""));
    assert(strcmp(out->data, "{\"data\":{\"__typename\":\"Query\"}}") == 0);
    cwist_sstring_destroy(out);
    cJSON_free(req_json);

    assert(cJSON_ReplaceItemInObjectCaseSensitive(
        req, "query",
        cJSON_CreateString("{ __typename user @skip(if: true) { bad: id(p: ) } }")));
    req_json = cJSON_PrintUnformatted(req);
    assert(req_json != NULL);
    out = NULL;
    assert(cwist_graphql_execute(schema, req_json, &out).error.err_i16 == 0);
    assert(out != NULL && strstr(out->data, "Unsupported argument value format"));
    cwist_sstring_destroy(out);
    cJSON_free(req_json);

    cJSON_Delete(req);
    cwist_graphql_schema_destroy(schema);
    puts("GraphQL alias collision and Pass-1 variable budget: OK");
}

int main(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(schema);

    assert(cwist_graphql_add_query(schema, "greet", hello_resolver, NULL));
    assert(cwist_graphql_add_mutation(schema, "createUser", create_user_mutation, NULL));

    /* Test 1: Query with field argument */
    cwist_sstring *out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet(name: \\\"alice\\\") }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "\"greet\":\"hello alice\""));
    cwist_sstring_destroy(out);

    /* Test 2: Query with Field Alias */
    out = NULL;
    assert(
        cwist_graphql_execute(schema, "{\"query\":\"{ myAlias: greet }\"}", &out).error.err_i16 ==
        0);
    assert(strstr(out->data, "\"myAlias\":\"hello world\""));
    cwist_sstring_destroy(out);

    /* Test 3: Mutation execution */
    out = NULL;
    assert(cwist_graphql_execute(schema,
                                 "{\"query\":\"mutation { createUser(name: \\\"bob\\\") }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "\"createUser\":{\"id\":42,\"name\":\"bob\"}"));
    cwist_sstring_destroy(out);

    /* Test 4: Variable replacement in arguments */
    out = NULL;
    assert(
        cwist_graphql_execute(
            schema,
            "{\"query\":\"{ greet(name: $userName) }\", \"variables\": {\"userName\": \"charlie\"}}",
            &out)
            .error.err_i16 == 0);
    assert(strstr(out->data, "\"greet\":\"hello charlie\""));
    cwist_sstring_destroy(out);

    /* Test 5: Unterminated string argument */
    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet(name: \\\"unterminated) }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Unterminated string in argument"));
    cwist_sstring_destroy(out);

    /* Test 6: Missing selection set brace */
    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"query Foo\"}", &out).error.err_i16 == 0);
    assert(strstr(out->data, "Expected '{' to begin selection set"));
    cwist_sstring_destroy(out);

    /* Invalid operations never invoke resolvers. */
    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"mutation { createUser(name: ) }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Unsupported argument value format"));
    assert(mutation_count == 1);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"mutation { missing createUser }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Cannot query field"));
    assert(mutation_count == 1);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"mutation { createUser } trailing\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Unexpected trailing content"));
    assert(mutation_count == 1);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"mutation { createUser\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Unterminated selection set"));
    assert(mutation_count == 1);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(
               schema, "{\"query\":\"mutation { createUser(name: \\\"bad\\\\q\\\") }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Invalid string escape sequence"));
    assert(mutation_count == 1);
    cwist_sstring_destroy(out);

    /* Names and argument names are not truncated. */
    char long_name[129];
    char long_name_b[130];
    memset(long_name, 'a', 128);
    memset(long_name_b, 'a', 128);
    long_name[128] = '\0';
    long_name_b[128] = 'b';
    long_name_b[129] = '\0';
    assert(cwist_graphql_add_query(schema, long_name, hello_resolver, NULL));
    assert(cwist_graphql_add_query(schema, long_name_b, hello_resolver, NULL));
    char query[1024];
    snprintf(query, sizeof(query), "{\"query\":\"{ %s %s }\"}", long_name, long_name_b);
    out = NULL;
    assert(cwist_graphql_execute(schema, query, &out).error.err_i16 == 0);
    assert(strstr(out->data, long_name));
    assert(strstr(out->data, long_name_b));
    cwist_sstring_destroy(out);

    snprintf(query, sizeof(query), "{\"query\":\"{ greet(%s: \\\"long argument\\\") }\"}",
             long_name);
    out = NULL;
    assert(cwist_graphql_execute(schema, query, &out).error.err_i16 == 0);
    assert(strcmp(last_name, "long argument") == 0);
    cwist_sstring_destroy(out);

    snprintf(query, sizeof(query), "subscription { %s }", long_name);
    char subscription_field[512];
    cJSON *subscription_args = NULL;
    assert(cwist_graphql_parse_subscription(query, NULL, subscription_field,
                                            sizeof(subscription_field), &subscription_args));
    assert(strcmp(subscription_field, long_name) == 0);
    assert(subscription_args == NULL);

    /* GraphQL string escapes produce their represented characters. */
    cJSON *request = cJSON_CreateObject();
    assert(request != NULL);
    cJSON_AddStringToObject(request, "query",
                            "{ greet(name: \"line\\nquote\\\" slash\\\\ snowman\\u2603 "
                            "music\\uD834\\uDD1E\") }");
    char *raw_request = cJSON_PrintUnformatted(request);
    assert(raw_request != NULL);
    out = NULL;
    assert(cwist_graphql_execute(schema, raw_request, &out).error.err_i16 == 0);
    assert(strcmp(last_name, "line\nquote\" slash\\ snowman\342\230\203 music\360\235\204\236") ==
           0);
    cwist_sstring_destroy(out);
    free(raw_request);
    cJSON_Delete(request);

    out = NULL;
    assert(
        cwist_graphql_execute(schema, "{\"query\":\"{ greet } trailing\"}", &out).error.err_i16 ==
        0);
    assert(strstr(out->data, "Unexpected trailing content"));
    assert(query_count == 7);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet greet }\"}", &out).error.err_i16 ==
           0);
    const char *first = strstr(out->data, "\"greet\":");
    assert(first != NULL && strstr(first + 1, "\"greet\":") == NULL);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(
               schema, "{\"query\":\"{ greet(name: \\\"}\\\") { child } other: greet }\"}", &out)
               .error.err_i16 == 0);
    assert(strstr(out->data, "Selection set cannot be applied to a scalar value"));
    assert(strstr(out->data, "\"other\":\"hello world\""));
    cwist_sstring_destroy(out);

    out = NULL;
    assert(
        cwist_graphql_execute(
            schema, "{\"query\":\"mutation { createUser(name: \\\"bob\\\") { id name } }\"}", &out)
            .error.err_i16 == 0);
    assert(strstr(out->data, "\"id\":42"));
    assert(strstr(out->data, "\"name\":\"bob\""));
    cwist_sstring_destroy(out);

    out = NULL;
    assert(
        cwist_graphql_execute(
            schema,
            "{\"query\":\"mutation { createUser(name: \\\"bob\\\") { id } createUser(name: \\\"bob\\\") { name } }\"}",
            &out)
            .error.err_i16 == 0);
    assert(strstr(out->data, "\"id\":42"));
    assert(strstr(out->data, "\"name\":\"bob\""));
    const char *create = strstr(out->data, "\"createUser\":");
    assert(create != NULL && strstr(create + 1, "\"createUser\":") == NULL);
    cwist_sstring_destroy(out);

    out = NULL;
    assert(cwist_graphql_execute(schema, "{\"query\":\"{ greet }\\u0000 trailing\"}", &out)
               .error.err_i16 != 0);
    assert(out == NULL);

    /* #1922 item 4: cwist_graphql_serve() must reject raw NUL bytes in body. */
    {
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_response *res = cwist_http_response_create();
        assert(req != NULL && res != NULL);
        req->method = CWIST_HTTP_POST;
        static const char raw_nul_body[] = "{\"query\":\"{ greet }\"}\0trailing";
        cwist_error_t assign_err =
            cwist_sstring_assign_len(req->body, raw_nul_body, sizeof(raw_nul_body) - 1);
        assert(cwist_error_is_ok(&assign_err));
        cwist_error_dispose(&assign_err);
        cwist_graphql_serve(schema, req, res);
        assert(res->status_code == CWIST_HTTP_BAD_REQUEST);
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
    }

    cwist_graphql_schema_destroy(schema);
    test_variable_defaults_and_comments();
    test_nested_selection();
    test_number_arguments();
    test_request_validation_and_operation_selection();
    test_graphql_budgets();
    test_graphql_literals_directives_and_typename();
    test_alias_collision_and_pass1_var_budget();
#ifdef CWIST_TEST_WRAP
    test_graphql_allocation_failures();
    test_output_allocation_failures();
#endif
    puts("All GraphQL advanced tests passed successfully.");
    return 0;
}
