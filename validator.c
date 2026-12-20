/*
 * JSON Schema Validator - Core validation logic implementation
 */

#include "php.h"
#include "ext/standard/info.h"
#include "ext/pcre/php_pcre.h"
#include "ext/json/php_json.h"
#include "zend_smart_str.h"
#include "php_json_schema.h"
#include "validator.h"
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#ifdef PHP_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

/* Path segment structure (opaque in header) */
struct _json_schema_path_segment {
    char *segment;           /* Segment string (owned) */
    zend_long index;         /* Index for array access (-1 if string segment) */
    int is_index;            /* 1 if index, 0 if string */
};

/* Forward declarations */
static int validate_against_schema(zval *data, zval *schema, json_schema_context *ctx);
static void json_schema_context_index_schema(json_schema_context *ctx, zval *schema, zend_string *base_uri, int is_document_root, int depth);

/* ============================================================================
 * URI and registry helpers for $ref resolution
 * ========================================================================== */

static zend_string *json_schema_empty_string(void)
{
    return zend_string_init("", 0, 0);
}

static zend_string *json_schema_ptr_key(const void *ptr)
{
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%p", ptr);
    return zend_string_init(buf, len > 0 ? (size_t)len : 0, 0);
}

static int uri_has_scheme(const char *uri, size_t len)
{
    if (len == 0 || !isalpha((unsigned char)uri[0])) {
        return 0;
    }

    for (size_t i = 1; i < len; i++) {
        char c = uri[i];
        if (c == ':') {
            return 1;
        }
        if (c == '/' || c == '?' || c == '#') {
            return 0;
        }
        if (!(isalnum((unsigned char)c) || c == '+' || c == '-' || c == '.')) {
            return 0;
        }
    }

    return 0;
}

static zend_string *uri_without_fragment(zend_string *uri)
{
    const char *hash = memchr(ZSTR_VAL(uri), '#', ZSTR_LEN(uri));
    if (!hash) {
        return zend_string_copy(uri);
    }
    return zend_string_init(ZSTR_VAL(uri), (size_t)(hash - ZSTR_VAL(uri)), 0);
}

static zend_string *uri_fragment(zend_string *uri)
{
    const char *hash = memchr(ZSTR_VAL(uri), '#', ZSTR_LEN(uri));
    if (!hash) {
        return NULL;
    }
    return zend_string_init(hash + 1, ZSTR_LEN(uri) - (size_t)(hash - ZSTR_VAL(uri)) - 1, 0);
}

static zend_string *uri_scheme_authority_prefix(zend_string *base_doc)
{
    const char *s = ZSTR_VAL(base_doc);
    size_t len = ZSTR_LEN(base_doc);

    if (!uri_has_scheme(s, len)) {
        return json_schema_empty_string();
    }

    const char *colon = memchr(s, ':', len);
    if (!colon) {
        return json_schema_empty_string();
    }

    size_t prefix_len = (size_t)(colon - s) + 1;
    if (prefix_len + 2 <= len && s[prefix_len] == '/' && s[prefix_len + 1] == '/') {
        size_t i = prefix_len + 2;
        while (i < len && s[i] != '/' && s[i] != '?' && s[i] != '#') {
            i++;
        }
        prefix_len = i;
    }

    return zend_string_init(s, prefix_len, 0);
}

static zend_string *uri_directory(zend_string *base_doc)
{
    const char *s = ZSTR_VAL(base_doc);
    size_t len = ZSTR_LEN(base_doc);
    size_t end = 0;

    while (end < len && s[end] != '?' && s[end] != '#') {
        end++;
    }

    if (end == 0) {
        return json_schema_empty_string();
    }

    size_t search_start = 0;
    size_t scheme_len = 0;

    if (uri_has_scheme(s, end)) {
        const char *colon = memchr(s, ':', end);
        scheme_len = (size_t)(colon - s) + 1;

        if (scheme_len + 2 <= end && s[scheme_len] == '/' && s[scheme_len + 1] == '/') {
            /* URI has an authority component: the path starts at the next slash. */
            size_t path_start = scheme_len + 2;
            while (path_start < end && s[path_start] != '/') {
                path_start++;
            }

            if (path_start == end) {
                /* Authority present with an empty path: merge with "/" per RFC 3986 §5.2.3. */
                smart_str out = {0};
                smart_str_appendl(&out, s, end);
                smart_str_appendc(&out, '/');
                smart_str_0(&out);
                return smart_str_extract(&out);
            }

            search_start = path_start;
        } else {
            search_start = scheme_len;
        }
    }

    const char *slash = NULL;
    for (size_t i = search_start; i < end; i++) {
        if (s[i] == '/') {
            slash = s + i;
        }
    }

    if (!slash) {
        if (scheme_len > 0) {
            return zend_string_init(s, scheme_len, 0);
        }
        return json_schema_empty_string();
    }

    return zend_string_init(s, (size_t)(slash - s) + 1, 0);
}

static void smart_str_remove_last_segment(smart_str *out)
{
    if (!out->s || ZSTR_LEN(out->s) == 0) {
        return;
    }
    size_t len = ZSTR_LEN(out->s);
    char *buf = ZSTR_VAL(out->s);
    size_t i = len;
    while (i > 0 && buf[i - 1] != '/') {
        i--;
    }
    if (i == 0) {
        len = 0;
    } else {
        len = i - 1;
    }
    out->s->len = len;
    buf[len] = '\0';
}

static zend_string *uri_remove_dot_segments(zend_string *uri)
{
    const char *s = ZSTR_VAL(uri);
    size_t len = ZSTR_LEN(uri);
    size_t path_start = 0;
    size_t path_end = 0;

    if (uri_has_scheme(s, len)) {
        const char *colon = memchr(s, ':', len);
        path_start = (size_t)(colon - s) + 1;
        if (path_start + 2 <= len && s[path_start] == '/' && s[path_start + 1] == '/') {
            path_start += 2;
            while (path_start < len && s[path_start] != '/' && s[path_start] != '?' && s[path_start] != '#') {
                path_start++;
            }
        }
    }

    path_end = path_start;
    while (path_end < len && s[path_end] != '?' && s[path_end] != '#') {
        path_end++;
    }

    if (path_end <= path_start) {
        return zend_string_copy(uri);
    }

    smart_str out = {0};
    const char *in = s + path_start;
    size_t in_len = path_end - path_start;
    static const char slash[] = "/";

    while (in_len > 0) {
        if (in_len >= 3 && memcmp(in, "../", 3) == 0) {
            in += 3;
            in_len -= 3;
        } else if (in_len >= 2 && memcmp(in, "./", 2) == 0) {
            in += 2;
            in_len -= 2;
        } else if (in_len >= 3 && memcmp(in, "/./", 3) == 0) {
            in += 2;
            in_len -= 2;
        } else if (in_len == 2 && memcmp(in, "/.", 2) == 0) {
            in = slash;
            in_len = 1;
        } else if (in_len >= 4 && memcmp(in, "/../", 4) == 0) {
            in += 3;
            in_len -= 3;
            smart_str_remove_last_segment(&out);
        } else if (in_len == 3 && memcmp(in, "/..", 3) == 0) {
            in = slash;
            in_len = 1;
            smart_str_remove_last_segment(&out);
        } else if (in_len == 1 && in[0] == '.') {
            in_len = 0;
        } else if (in_len == 2 && memcmp(in, "..", 2) == 0) {
            in_len = 0;
        } else {
            size_t seg_len = 0;
            if (in[0] == '/') {
                seg_len = 1;
            }
            while (seg_len < in_len && in[seg_len] != '/') {
                seg_len++;
            }
            smart_str_appendl(&out, in, seg_len);
            in += seg_len;
            in_len -= seg_len;
        }
    }

    smart_str_0(&out);
    smart_str final = {0};
    smart_str_appendl(&final, s, path_start);
    if (out.s) {
        smart_str_append(&final, out.s);
        zend_string_release(out.s);
    }
    if (path_end < len) {
        smart_str_appendl(&final, s + path_end, len - path_end);
    }
    smart_str_0(&final);
    return smart_str_extract(&final);
}

static zend_string *uri_resolve(zend_string *base_uri, zend_string *ref)
{
    zend_string *base_doc = base_uri ? uri_without_fragment(base_uri) : json_schema_empty_string();
    zend_string *result;

    if (uri_has_scheme(ZSTR_VAL(ref), ZSTR_LEN(ref))) {
        zend_string_release(base_doc);
        result = uri_remove_dot_segments(ref);
        return result;
    }

    if (ZSTR_LEN(ref) == 0) {
        return base_doc;
    }

    if (ZSTR_VAL(ref)[0] == '#') {
        smart_str out = {0};
        smart_str_append(&out, base_doc);
        smart_str_append(&out, ref);
        smart_str_0(&out);
        zend_string_release(base_doc);
        return smart_str_extract(&out);
    }

    /* Network-path reference (RFC 3986 §4.2): "//host/path" inherits the
     * scheme from the base URI but replaces authority and path. */
    if (ZSTR_LEN(ref) >= 2 && ZSTR_VAL(ref)[0] == '/' && ZSTR_VAL(ref)[1] == '/') {
        const char *s = ZSTR_VAL(base_doc);
        size_t len = ZSTR_LEN(base_doc);
        const char *colon = uri_has_scheme(s, len) ? memchr(s, ':', len) : NULL;
        smart_str out = {0};
        if (colon) {
            smart_str_appendl(&out, s, (size_t)(colon - s) + 1);
        }
        smart_str_append(&out, ref);
        smart_str_0(&out);
        zend_string_release(base_doc);
        result = smart_str_extract(&out);
        zend_string *normalized = uri_remove_dot_segments(result);
        zend_string_release(result);
        return normalized;
    }

    if (ZSTR_VAL(ref)[0] == '/') {
        zend_string *prefix = uri_scheme_authority_prefix(base_doc);
        smart_str out = {0};
        smart_str_append(&out, prefix);
        smart_str_append(&out, ref);
        smart_str_0(&out);
        zend_string_release(prefix);
        zend_string_release(base_doc);
        result = smart_str_extract(&out);
        zend_string *normalized = uri_remove_dot_segments(result);
        zend_string_release(result);
        return normalized;
    }

    /* Query-only reference (RFC 3986 §4.2): "?query" replaces the query on
     * the current document while keeping scheme, authority, and path. */
    if (ZSTR_VAL(ref)[0] == '?') {
        const char *s = ZSTR_VAL(base_doc);
        size_t len = ZSTR_LEN(base_doc);
        size_t path_len = 0;
        while (path_len < len && s[path_len] != '?') {
            path_len++;
        }
        smart_str out = {0};
        smart_str_appendl(&out, s, path_len);
        smart_str_append(&out, ref);
        smart_str_0(&out);
        zend_string_release(base_doc);
        return smart_str_extract(&out);
    }

    zend_string *dir = uri_directory(base_doc);
    smart_str out = {0};
    smart_str_append(&out, dir);
    smart_str_append(&out, ref);
    smart_str_0(&out);
    zend_string_release(dir);
    zend_string_release(base_doc);
    result = smart_str_extract(&out);
    zend_string *normalized = uri_remove_dot_segments(result);
    zend_string_release(result);
    return normalized;
}

static void registry_set_schema_base(json_schema_context *ctx, zval *schema, zend_string *base_uri)
{
    if (!ctx->schema_base_uris) {
        return;
    }

    zend_string *key = json_schema_ptr_key(schema);
    zval value;
    ZVAL_STR_COPY(&value, base_uri);
    zend_hash_update(ctx->schema_base_uris, key, &value);
    zend_string_release(key);
}

static int registry_has_schema_base(json_schema_context *ctx, zval *schema)
{
    if (!ctx->schema_base_uris) {
        return 0;
    }
    zend_string *key = json_schema_ptr_key(schema);
    int exists = zend_hash_exists(ctx->schema_base_uris, key);
    zend_string_release(key);
    return exists;
}

static zend_string *registry_get_schema_base(json_schema_context *ctx, zval *schema)
{
    if (ctx->schema_base_uris) {
        zend_string *key = json_schema_ptr_key(schema);
        zval *value = zend_hash_find(ctx->schema_base_uris, key);
        zend_string_release(key);
        if (value && Z_TYPE_P(value) == IS_STRING) {
            return Z_STR_P(value);
        }
    }

    if (ctx->base_uri) {
        return ctx->base_uri;
    }

    return NULL;
}

static void registry_set_uri(json_schema_context *ctx, zend_string *uri, zval *schema)
{
    if (!ctx->schema_uri_map || !uri) {
        return;
    }

    zval value;
    ZVAL_LONG(&value, (zend_long)(uintptr_t)schema);
    zend_hash_update(ctx->schema_uri_map, uri, &value);
}

static zval *registry_get_uri(json_schema_context *ctx, zend_string *uri)
{
    if (!ctx->schema_uri_map || !uri) {
        return NULL;
    }

    zval *value = zend_hash_find(ctx->schema_uri_map, uri);
    if (!value || Z_TYPE_P(value) != IS_LONG) {
        return NULL;
    }

    return (zval *)(uintptr_t)Z_LVAL_P(value);
}

/* ============================================================================
 * Context Management
 * ========================================================================== */

json_schema_context *json_schema_context_create(int check_mode)
{
    json_schema_context *ctx = emalloc(sizeof(json_schema_context));
    ctx->check_mode = check_mode;
    ctx->errors = NULL;
    ctx->errors_tail = NULL;
    ctx->error_count = 0;
    ctx->root_schema = NULL;

    /* Recursion depth tracking */
    ctx->depth = 0;
    ctx->max_depth = JSON_SCHEMA_MAX_DEPTH;

    /* Lazy path evaluation - start with reasonable capacity */
    ctx->path_capacity = 32;
    ctx->path_segments = emalloc(ctx->path_capacity * sizeof(json_schema_path_segment));
    ctx->path_depth = 0;

    /* External $ref resolution */
    ZVAL_UNDEF(&ctx->ref_resolver);
    ctx->base_uri = NULL;
    ctx->resolved_schemas = NULL;
    ctx->unresolved_schemas = NULL;

    /* Draft and $ref registry */
    ctx->draft = JSON_SCHEMA_DRAFT_AUTO;
    ALLOC_HASHTABLE(ctx->schema_base_uris);
    zend_hash_init(ctx->schema_base_uris, 32, NULL, ZVAL_PTR_DTOR, 0);
    ALLOC_HASHTABLE(ctx->schema_uri_map);
    zend_hash_init(ctx->schema_uri_map, 32, NULL, NULL, 0);

    ZVAL_UNDEF(&ctx->schema_copy);
    ctx->fatal_error = NULL;

    return ctx;
}

/* Helper to free a chain of error nodes */
static void json_schema_free_error_chain(json_schema_error *error)
{
    while (error) {
        json_schema_error *next = error->next;
        if (error->message) zend_string_release(error->message);
        if (error->property) zend_string_release(error->property);
        if (error->pointer) zend_string_release(error->pointer);
        efree(error);
        error = next;
    }
}

void json_schema_context_free(json_schema_context *ctx)
{
    json_schema_free_error_chain(ctx->errors);

    /* Free path segments */
    for (int i = 0; i < ctx->path_depth; i++) {
        if (ctx->path_segments[i].segment) {
            efree(ctx->path_segments[i].segment);
        }
    }
    efree(ctx->path_segments);

    /* Free external ref resolver resources */
    if (Z_TYPE(ctx->ref_resolver) != IS_UNDEF) {
        zval_ptr_dtor(&ctx->ref_resolver);
    }
    if (ctx->base_uri) {
        zend_string_release(ctx->base_uri);
    }
    if (ctx->resolved_schemas) {
        zend_hash_destroy(ctx->resolved_schemas);
        FREE_HASHTABLE(ctx->resolved_schemas);
    }
    if (ctx->unresolved_schemas) {
        zend_hash_destroy(ctx->unresolved_schemas);
        FREE_HASHTABLE(ctx->unresolved_schemas);
    }
    if (ctx->schema_base_uris) {
        zend_hash_destroy(ctx->schema_base_uris);
        FREE_HASHTABLE(ctx->schema_base_uris);
    }
    if (ctx->schema_uri_map) {
        zend_hash_destroy(ctx->schema_uri_map);
        FREE_HASHTABLE(ctx->schema_uri_map);
    }

    zval_ptr_dtor(&ctx->schema_copy);
    json_schema_free_error_chain(ctx->fatal_error);

    efree(ctx);
}

/* Build JSON Pointer path from segments (lazy evaluation) - internal */
static zend_string *json_schema_context_build_path(json_schema_context *ctx)
{
    if (ctx->path_depth == 0) {
        return zend_string_init("", 0, 0);
    }

    smart_str path = {0};
    for (int i = 0; i < ctx->path_depth; i++) {
        smart_str_appendc(&path, '/');
        if (ctx->path_segments[i].is_index) {
            smart_str_append_long(&path, ctx->path_segments[i].index);
        } else {
            /* Escape special characters for JSON Pointer (RFC 6901) */
            const char *seg = ctx->path_segments[i].segment;
            while (*seg) {
                if (*seg == '~') {
                    smart_str_appendl(&path, "~0", 2);
                } else if (*seg == '/') {
                    smart_str_appendl(&path, "~1", 2);
                } else {
                    smart_str_appendc(&path, *seg);
                }
                seg++;
            }
        }
    }
    smart_str_0(&path);
    return smart_str_extract(&path);
}

/* Build dot-notation property path from segments - internal */
static zend_string *json_schema_context_build_property(json_schema_context *ctx)
{
    if (ctx->path_depth == 0) {
        return zend_string_init("", 0, 0);
    }

    smart_str prop = {0};
    for (int i = 0; i < ctx->path_depth; i++) {
        if (i > 0) {
            smart_str_appendc(&prop, '.');
        }
        if (ctx->path_segments[i].is_index) {
            smart_str_append_long(&prop, ctx->path_segments[i].index);
        } else {
            smart_str_appends(&prop, ctx->path_segments[i].segment);
        }
    }
    smart_str_0(&prop);
    return smart_str_extract(&prop);
}

void json_schema_context_add_error(json_schema_context *ctx, int constraint, const char *message, const char *property)
{
    json_schema_error *error = emalloc(sizeof(json_schema_error));
    error->message = zend_string_init(message, strlen(message), 0);
    zend_string *parent_property = json_schema_context_build_property(ctx);
    if (property && property[0] != '\0') {
        if (ZSTR_LEN(parent_property) > 0) {
            smart_str combined = {0};
            smart_str_append(&combined, parent_property);
            smart_str_appendc(&combined, '.');
            smart_str_appends(&combined, property);
            smart_str_0(&combined);
            error->property = smart_str_extract(&combined);
            zend_string_release(parent_property);
        } else {
            zend_string_release(parent_property);
            error->property = zend_string_init(property, strlen(property), 0);
        }
    } else {
        error->property = parent_property;
    }
    error->pointer = json_schema_context_build_path(ctx);
    error->constraint = constraint;
    error->next = NULL;

    if (ctx->errors_tail) {
        ctx->errors_tail->next = error;
    } else {
        ctx->errors = error;
    }
    ctx->errors_tail = error;
    ctx->error_count++;
}

void json_schema_context_truncate_errors(json_schema_context *ctx, int target_count)
{
    if (ctx->error_count <= target_count) {
        return;
    }

    /* Guard against negative target_count */
    if (target_count <= 0) {
        json_schema_free_error_chain(ctx->errors);
        ctx->errors = NULL;
        ctx->errors_tail = NULL;
        ctx->error_count = 0;
        return;
    }

    /* Find the node at target_count position */
    json_schema_error *current = ctx->errors;
    for (int i = 1; i < target_count && current; i++) {
        current = current->next;
    }

    /* Free nodes after current */
    if (current) {
        json_schema_error *to_free = current->next;
        current->next = NULL;
        ctx->errors_tail = current;
        json_schema_free_error_chain(to_free);
    }

    ctx->error_count = target_count;
}

void json_schema_context_push_path(json_schema_context *ctx, const char *segment)
{
    /* Expand capacity if needed */
    if (ctx->path_depth >= ctx->path_capacity) {
        ctx->path_capacity *= 2;
        ctx->path_segments = erealloc(ctx->path_segments,
            ctx->path_capacity * sizeof(json_schema_path_segment));
    }

    /* Add string segment */
    ctx->path_segments[ctx->path_depth].segment = estrdup(segment);
    ctx->path_segments[ctx->path_depth].index = -1;
    ctx->path_segments[ctx->path_depth].is_index = 0;
    ctx->path_depth++;
}

void json_schema_context_push_path_index(json_schema_context *ctx, zend_long index)
{
    /* Expand capacity if needed */
    if (ctx->path_depth >= ctx->path_capacity) {
        ctx->path_capacity *= 2;
        ctx->path_segments = erealloc(ctx->path_segments,
            ctx->path_capacity * sizeof(json_schema_path_segment));
    }

    /* Add index segment */
    ctx->path_segments[ctx->path_depth].segment = NULL;
    ctx->path_segments[ctx->path_depth].index = index;
    ctx->path_segments[ctx->path_depth].is_index = 1;
    ctx->path_depth++;
}

void json_schema_context_pop_path(json_schema_context *ctx)
{
    if (ctx->path_depth > 0) {
        ctx->path_depth--;
        if (ctx->path_segments[ctx->path_depth].segment) {
            efree(ctx->path_segments[ctx->path_depth].segment);
            ctx->path_segments[ctx->path_depth].segment = NULL;
        }
    }
}

/* External $ref resolver management */
void json_schema_context_set_resolver(json_schema_context *ctx, zval *resolver)
{
    if (Z_TYPE(ctx->ref_resolver) != IS_UNDEF) {
        zval_ptr_dtor(&ctx->ref_resolver);
    }
    if (resolver && Z_TYPE_P(resolver) != IS_NULL) {
        ZVAL_COPY(&ctx->ref_resolver, resolver);
    } else {
        ZVAL_UNDEF(&ctx->ref_resolver);
    }
}

void json_schema_context_set_base_uri(json_schema_context *ctx, zend_string *base_uri)
{
    if (ctx->base_uri) {
        zend_string_release(ctx->base_uri);
    }
    if (base_uri) {
        ctx->base_uri = zend_string_copy(base_uri);
    } else {
        ctx->base_uri = NULL;
    }
}

int json_schema_context_set_draft(json_schema_context *ctx, zend_string *draft)
{
    if (!draft) {
        ctx->draft = JSON_SCHEMA_DRAFT_AUTO;
        return 1;
    }

    if (zend_string_equals_literal_ci(draft, "draft4") ||
        zend_string_equals_literal_ci(draft, "draft-04") ||
        zend_string_equals_literal_ci(draft, "4")) {
        ctx->draft = JSON_SCHEMA_DRAFT_04;
        return 1;
    }
    if (zend_string_equals_literal_ci(draft, "draft6") ||
        zend_string_equals_literal_ci(draft, "draft-06") ||
        zend_string_equals_literal_ci(draft, "6")) {
        ctx->draft = JSON_SCHEMA_DRAFT_06;
        return 1;
    }
    if (zend_string_equals_literal_ci(draft, "draft7") ||
        zend_string_equals_literal_ci(draft, "draft-07") ||
        zend_string_equals_literal_ci(draft, "7")) {
        ctx->draft = JSON_SCHEMA_DRAFT_07;
        return 1;
    }

    ctx->draft = JSON_SCHEMA_DRAFT_AUTO;
    return 0;
}

/* ============================================================================
 * Utility Functions
 * ========================================================================== */

zend_string *json_schema_get_type_name(zval *data)
{
    ZVAL_DEREF(data);
    switch (Z_TYPE_P(data)) {
        case IS_NULL:
            return zend_string_init("null", 4, 0);
        case IS_TRUE:
        case IS_FALSE:
            return zend_string_init("boolean", 7, 0);
        case IS_LONG:
            return zend_string_init("integer", 7, 0);
        case IS_DOUBLE:
            return zend_string_init("number", 6, 0);
        case IS_STRING:
            return zend_string_init("string", 6, 0);
        case IS_ARRAY:
            /* Check for sequential array vs object */
            {
                zend_ulong idx;
                zend_string *key;
                zend_ulong expected_idx = 0;

                ZEND_HASH_FOREACH_KEY(Z_ARRVAL_P(data), idx, key) {
                    if (key != NULL || idx != expected_idx) {
                        return zend_string_init("object", 6, 0);
                    }
                    expected_idx++;
                } ZEND_HASH_FOREACH_END();

                /* Sequential array (including empty) is array */
                return zend_string_init("array", 5, 0);
            }
        case IS_OBJECT:
            return zend_string_init("object", 6, 0);
        default:
            return zend_string_init("unknown", 7, 0);
    }
}

int json_schema_is_type(zval *data, const char *type)
{
    ZVAL_DEREF(data);
    if (strcmp(type, "null") == 0) {
        return Z_TYPE_P(data) == IS_NULL;
    }
    if (strcmp(type, "boolean") == 0) {
        return Z_TYPE_P(data) == IS_TRUE || Z_TYPE_P(data) == IS_FALSE;
    }
    if (strcmp(type, "integer") == 0) {
        if (Z_TYPE_P(data) == IS_LONG) {
            return 1;
        }
        /* Also accept doubles that are whole numbers */
        if (Z_TYPE_P(data) == IS_DOUBLE) {
            double val = Z_DVAL_P(data);
            return floor(val) == val && !isinf(val) && !isnan(val);
        }
        return 0;
    }
    if (strcmp(type, "number") == 0) {
        if (Z_TYPE_P(data) == IS_LONG) {
            return 1;
        }
        return Z_TYPE_P(data) == IS_DOUBLE && isfinite(Z_DVAL_P(data));
    }
    if (strcmp(type, "string") == 0) {
        return Z_TYPE_P(data) == IS_STRING;
    }
    if (strcmp(type, "array") == 0) {
        if (Z_TYPE_P(data) != IS_ARRAY) {
            return 0;
        }
        /* Must be sequential array */
        zend_ulong idx;
        zend_string *key;
        zend_ulong expected_idx = 0;

        if (zend_hash_num_elements(Z_ARRVAL_P(data)) == 0) {
            return 1;
        }

        ZEND_HASH_FOREACH_KEY(Z_ARRVAL_P(data), idx, key) {
            if (key != NULL || idx != expected_idx) {
                return 0;
            }
            expected_idx++;
        } ZEND_HASH_FOREACH_END();

        return 1;
    }
    if (strcmp(type, "object") == 0) {
        if (Z_TYPE_P(data) == IS_OBJECT) {
            return 1;
        }
        if (Z_TYPE_P(data) == IS_ARRAY) {
            /* Check for associative array (has string keys) */
            zend_ulong idx;
            zend_string *key;
            zend_ulong expected_idx = 0;

            ZEND_HASH_FOREACH_KEY(Z_ARRVAL_P(data), idx, key) {
                if (key != NULL || idx != expected_idx) {
                    return 1;
                }
                expected_idx++;
            } ZEND_HASH_FOREACH_END();

            /* Sequential array (including empty array) is NOT an object */
            return 0;
        }
        return 0;
    }

    return 0;
}

static int is_std_object(zval *zv)
{
    return Z_TYPE_P(zv) == IS_OBJECT && Z_OBJCE_P(zv) == zend_standard_class_def;
}

/* Internal marker representing a JSON empty object once converted from stdClass to an array. */
static const char json_schema_empty_object_key[] = "\0json_schema_empty_object";
#define JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN (sizeof(json_schema_empty_object_key) - 1)

static int is_schema_object_array(zval *zv)
{
    if (Z_TYPE_P(zv) != IS_ARRAY) {
        return 0;
    }
    return zend_hash_str_exists(Z_ARRVAL_P(zv), json_schema_empty_object_key, JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN) != 0;
}

static int is_schema_marker_key(zend_string *key)
{
    return key && ZSTR_LEN(key) == JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN &&
        memcmp(ZSTR_VAL(key), json_schema_empty_object_key, JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN) == 0;
}

/*
 * Copy a schema with references resolved and every stdClass turned into an array,
 * keyed as json_decode($json, true) would.
 * Fails on nesting deeper than JSON_SCHEMA_MAX_DEPTH, which includes cyclic object graphs.
 */
static zend_result schema_to_array(zval *dst, zval *src, int depth)
{
    ZVAL_DEREF(src);
    if (depth > JSON_SCHEMA_MAX_DEPTH) {
        return FAILURE;
    }

    HashTable *ht;
    if (is_std_object(src)) {
        ht = Z_OBJPROP_P(src);
    } else if (Z_TYPE_P(src) == IS_ARRAY) {
        ht = Z_ARRVAL_P(src);
    } else {
        ZVAL_COPY(dst, src);
        return SUCCESS;
    }

    array_init_size(dst, zend_hash_num_elements(ht) + (is_std_object(src) ? 1 : 0));

    zend_string *key;
    zend_ulong idx;
    zval *val;
    ZEND_HASH_FOREACH_KEY_VAL_IND(ht, idx, key, val) {
        zval converted;
        if (schema_to_array(&converted, val, depth + 1) == FAILURE) {
            zval_ptr_dtor(dst);
            ZVAL_UNDEF(dst);
            return FAILURE;
        }
        if (key) {
            zend_symtable_update(Z_ARRVAL_P(dst), key, &converted);
        } else {
            zend_hash_index_update(Z_ARRVAL_P(dst), idx, &converted);
        }
    } ZEND_HASH_FOREACH_END();

    if (is_std_object(src)) {
        /* Mark arrays converted from stdClass as JSON objects, keeping {} distinct from [].
         * Numeric member names survive as keys, but the marker prevents list/object confusion. */
        zval marker;
        ZVAL_TRUE(&marker);
        zend_hash_str_update(Z_ARRVAL_P(dst), json_schema_empty_object_key, JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN, &marker);
    }

    return SUCCESS;
}

/* Keep the error just added so that it fails the validation even if a combinator drops it */
static int keep_fatal_error(json_schema_context *ctx)
{
    if (!ctx->fatal_error) {
        json_schema_error *added = ctx->errors_tail;
        json_schema_error *kept = emalloc(sizeof(json_schema_error));
        kept->message = zend_string_copy(added->message);
        kept->property = zend_string_copy(added->property);
        kept->pointer = zend_string_copy(added->pointer);
        kept->constraint = added->constraint;
        kept->next = NULL;
        ctx->fatal_error = kept;
    }
    return 0;
}

static int invalid_schema_error(zval *schema, json_schema_context *ctx)
{
    char msg[256];
    snprintf(msg, sizeof(msg), "Invalid schema: expected object or boolean, got %s",
        Z_TYPE_P(schema) == IS_OBJECT ? ZSTR_VAL(Z_OBJCE_P(schema)->name) : zend_zval_type_name(schema));
    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH, msg, NULL);
    return keep_fatal_error(ctx);
}

static int report_fatal_error(json_schema_context *ctx, int valid)
{
    json_schema_error *kept = ctx->fatal_error;
    if (!kept) {
        return valid;
    }
    ctx->fatal_error = NULL;

    for (json_schema_error *e = ctx->errors; e; e = e->next) {
        if (zend_string_equals(e->message, kept->message) && zend_string_equals(e->pointer, kept->pointer)) {
            json_schema_free_error_chain(kept);
            return 0;
        }
    }

    if (ctx->errors_tail) {
        ctx->errors_tail->next = kept;
    } else {
        ctx->errors = kept;
    }
    ctx->errors_tail = kept;
    ctx->error_count++;
    return 0;
}

#define COMPARE_DEPTH_EXCEEDED "Maximum comparison depth exceeded"

/* splitmix64 finalizer */
static zend_ulong mix_hash(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return (zend_ulong)x;
}

static HashTable *get_object_properties_ht(zval *obj)
{
    if (!obj || Z_TYPE_P(obj) != IS_OBJECT || Z_OBJ_HT_P(obj)->get_properties == NULL) {
        return NULL;
    }
    return Z_OBJPROP_P(obj);
}

static int is_mangled_non_public_key(zval *container, zend_string *key)
{
    return Z_TYPE_P(container) == IS_OBJECT && key && ZSTR_LEN(key) > 0 && ZSTR_VAL(key)[0] == '\0';
}

static zval *resolve_member_zval(zval *value)
{
    if (!value) {
        return NULL;
    }
    while (Z_TYPE_P(value) == IS_INDIRECT) {
        value = Z_INDIRECT_P(value);
        if (!value) {
            return NULL;
        }
    }
    ZVAL_DEREF(value);
    if (Z_TYPE_P(value) == IS_UNDEF) {
        return NULL;
    }
    return value;
}

static zend_ulong count_defined_members(zval *container, HashTable *ht)
{
    if (!ht) {
        return 0;
    }
    zend_ulong count = 0;
    zend_string *key;
    zval *value;
    ZEND_HASH_FOREACH_STR_KEY_VAL_IND(ht, key, value) {
        if (is_schema_marker_key(key) || is_mangled_non_public_key(container, key) || Z_TYPE_P(value) == IS_UNDEF) {
            continue;
        }
        count++;
    } ZEND_HASH_FOREACH_END();
    return count;
}

/* Compute hash for a JSON value - used for O(n) uniqueItems check */
static zend_ulong json_schema_value_hash(zval *val, int depth, int *too_deep)
{
    ZVAL_DEREF(val);
    zend_ulong hash = Z_TYPE_P(val);

    switch (Z_TYPE_P(val)) {
        case IS_NULL:
            return hash;
        case IS_TRUE:
            return hash ^ 1;
        case IS_FALSE:
            return hash;
        case IS_LONG:
        case IS_DOUBLE: {
            /* Numbers compare by their double value, so 1, 1.0 and -0.0, 0 must hash alike */
            union { double d; uint64_t u; } u;
            u.d = (Z_TYPE_P(val) == IS_LONG) ? (double)Z_LVAL_P(val) : Z_DVAL_P(val);
            if (u.d == 0) {
                u.d = 0;
            }
            return mix_hash(IS_DOUBLE ^ u.u);
        }
        case IS_STRING:
            return hash ^ ZSTR_HASH(Z_STR_P(val));
        case IS_ARRAY:
        case IS_OBJECT: {
            if (*too_deep || depth >= JSON_SCHEMA_MAX_COMPARE_DEPTH) {
                *too_deep = 1;
                return hash;
            }
            HashTable *ht = (Z_TYPE_P(val) == IS_ARRAY) ? Z_ARRVAL_P(val) : get_object_properties_ht(val);
            int is_json_array = !is_schema_object_array(val) && json_schema_is_type(val, "array");
            /* JSON arrays and objects are distinct types; equal values must hash alike. */
            hash = (is_json_array ? IS_ARRAY : IS_OBJECT) ^ ((zend_ulong)count_defined_members(val, ht) << 8);
            if (!ht) {
                return hash;
            }

            zend_string *key;
            zend_ulong idx;
            zval *elem;
            ZEND_HASH_FOREACH_KEY_VAL_IND(ht, idx, key, elem) {
                if (is_schema_marker_key(key) || is_mangled_non_public_key(val, key) || Z_TYPE_P(elem) == IS_UNDEF) {
                    continue;
                }
                ZVAL_DEREF(elem);
                zend_ulong key_hash = idx;
                if (key && !ZEND_HANDLE_NUMERIC_STR(ZSTR_VAL(key), ZSTR_LEN(key), key_hash)) {
                    key_hash = ZSTR_HASH(key);
                }
                /* XOR keeps member order out of the hash; mixing each member stops equal values from cancelling out */
                hash ^= mix_hash((key_hash * 31) ^ json_schema_value_hash(elem, depth + 1, too_deep));
            } ZEND_HASH_FOREACH_END();
            return hash;
        }
        default:
            return hash;
    }
}

/* A numeric member name is an integer key in an array and a string key in an object */
static zval *find_member(HashTable *ht, zend_string *key, zend_ulong idx)
{
    if (!ht) {
        return NULL;
    }
    if (!key) {
        zval *found = resolve_member_zval(zend_hash_index_find(ht, idx));
        if (found) {
            return found;
        }
        zend_string *name = zend_long_to_str((zend_long)idx);
        found = resolve_member_zval(zend_hash_find(ht, name));
        zend_string_release(name);
        return found;
    }

    zval *found = resolve_member_zval(zend_hash_find(ht, key));
    if (!found && ZEND_HANDLE_NUMERIC_STR(ZSTR_VAL(key), ZSTR_LEN(key), idx)) {
        found = resolve_member_zval(zend_hash_index_find(ht, idx));
    }
    return found;
}

int json_schema_values_equal(zval *a, zval *b, int depth)
{
    ZVAL_DEREF(a);
    ZVAL_DEREF(b);

    /* Fast path: identity check */
    if (a == b) {
        return 1;
    }

    /* Handle array/object comparison - both are comparable in JSON context */
    int a_is_container = (Z_TYPE_P(a) == IS_ARRAY || Z_TYPE_P(a) == IS_OBJECT);
    int b_is_container = (Z_TYPE_P(b) == IS_ARRAY || Z_TYPE_P(b) == IS_OBJECT);

    if (a_is_container && b_is_container) {
        int a_is_json_array = !is_schema_object_array(a) && json_schema_is_type(a, "array");
        int b_is_json_array = !is_schema_object_array(b) && json_schema_is_type(b, "array");
        if (a_is_json_array != b_is_json_array) {
            return 0;
        }
        if (depth >= JSON_SCHEMA_MAX_COMPARE_DEPTH) {
            return -1;
        }
        HashTable *ht_a = (Z_TYPE_P(a) == IS_ARRAY) ? Z_ARRVAL_P(a) : get_object_properties_ht(a);
        HashTable *ht_b = (Z_TYPE_P(b) == IS_ARRAY) ? Z_ARRVAL_P(b) : get_object_properties_ht(b);

        zend_ulong count_a = count_defined_members(a, ht_a);
        zend_ulong count_b = count_defined_members(b, ht_b);
        if (count_a != count_b) {
            return 0;
        }
        if (count_a == 0) {
            return 1;
        }

        zend_string *key;
        zend_ulong idx;
        zval *val_a;

        ZEND_HASH_FOREACH_KEY_VAL_IND(ht_a, idx, key, val_a) {
            if (is_schema_marker_key(key) || is_mangled_non_public_key(a, key) || Z_TYPE_P(val_a) == IS_UNDEF) {
                continue;
            }
            zval *val_b = find_member(ht_b, key, idx);
            if (!val_b) {
                return 0;
            }
            int equal = json_schema_values_equal(val_a, val_b, depth + 1);
            if (equal != 1) {
                return equal;
            }
        } ZEND_HASH_FOREACH_END();

        return 1;
    }

    if (Z_TYPE_P(a) != Z_TYPE_P(b)) {
        /* Special case: integer and double can be equal */
        if ((Z_TYPE_P(a) == IS_LONG && Z_TYPE_P(b) == IS_DOUBLE) ||
            (Z_TYPE_P(a) == IS_DOUBLE && Z_TYPE_P(b) == IS_LONG)) {
            zend_long la = (Z_TYPE_P(a) == IS_LONG) ? Z_LVAL_P(a) : Z_LVAL_P(b);
            double db = (Z_TYPE_P(a) == IS_LONG) ? Z_DVAL_P(b) : Z_DVAL_P(a);
            if (!isfinite(db) || floor(db) != db) {
                return 0;
            }
            if (db < (double)ZEND_LONG_MIN || db >= 9223372036854775808.0) {
                return 0;
            }
            return la == (zend_long)db;
        }
        return 0;
    }

    switch (Z_TYPE_P(a)) {
        case IS_NULL:
            return 1;
        case IS_TRUE:
        case IS_FALSE:
            return Z_TYPE_P(a) == Z_TYPE_P(b);
        case IS_LONG:
            return Z_LVAL_P(a) == Z_LVAL_P(b);
        case IS_DOUBLE:
            return Z_DVAL_P(a) == Z_DVAL_P(b);
        case IS_STRING:
            return zend_string_equals(Z_STR_P(a), Z_STR_P(b));
        default:
            return 0;
    }
}

/* ============================================================================
 * Type Coercion
 * ========================================================================== */

static int parse_integer_string(zend_string *str, zend_long *out)
{
    const char *s = ZSTR_VAL(str);
    size_t len = ZSTR_LEN(str);
    if (len == 0) {
        return 0;
    }

    size_t i = 0;
    if (s[0] == '-' || s[0] == '+') {
        i = 1;
    }
    if (i >= len) {
        return 0;
    }
    for (size_t j = i; j < len; j++) {
        if (s[j] < '0' || s[j] > '9') {
            return 0;
        }
    }

    errno = 0;
    char *end = NULL;
    zend_long val = ZEND_STRTOL(s, &end, 10);
    if (errno == ERANGE || end != s + len) {
        return 0;
    }
    *out = val;
    return 1;
}

static int parse_number_string(zend_string *str, double *out)
{
    const char *s = ZSTR_VAL(str);
    size_t len = ZSTR_LEN(str);
    if (len == 0) {
        return 0;
    }

    size_t i = 0;
    if (s[i] == '-') {
        i++;
    }
    if (i >= len) {
        return 0;
    }

    size_t digits = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        i++;
        digits++;
    }
    if (digits == 0) {
        return 0;
    }
    if (i < len && s[i] == '.') {
        i++;
        size_t frac = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            i++;
            frac++;
        }
        if (frac == 0) {
            return 0;
        }
    }
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < len && (s[i] == '+' || s[i] == '-')) {
            i++;
        }
        size_t exp = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            i++;
            exp++;
        }
        if (exp == 0) {
            return 0;
        }
    }
    if (i != len) {
        return 0;
    }

    errno = 0;
    char *end = NULL;
    double val = strtod(s, &end);
    if (errno == ERANGE || end != s + len || !isfinite(val)) {
        return 0;
    }
    *out = val;
    return 1;
}

/* Convert a string to the requested primitive type without modifying the caller's data. */
int json_schema_coerce_type(zval *data, const char *target_type, zval *out)
{
    if (Z_TYPE_P(data) != IS_STRING) {
        return 0;
    }

    zend_string *str = Z_STR_P(data);

    if (strcmp(target_type, "integer") == 0) {
        zend_long val;
        if (parse_integer_string(str, &val)) {
            ZVAL_LONG(out, val);
            return 1;
        }
        return 0;
    }

    if (strcmp(target_type, "number") == 0) {
        double val;
        if (parse_number_string(str, &val)) {
            ZVAL_DOUBLE(out, val);
            return 1;
        }
        return 0;
    }

    if (strcmp(target_type, "boolean") == 0) {
        if (zend_string_equals_literal_ci(str, "true") ||
            zend_string_equals_literal(str, "1")) {
            ZVAL_TRUE(out);
            return 1;
        }
        if (zend_string_equals_literal_ci(str, "false") ||
            zend_string_equals_literal(str, "0")) {
            ZVAL_FALSE(out);
            return 1;
        }
        return 0;
    }

    if (strcmp(target_type, "null") == 0) {
        if (zend_string_equals_literal_ci(str, "null")) {
            ZVAL_NULL(out);
            return 1;
        }
        return 0;
    }

    return 0;
}

/* ============================================================================
 * String Validation
 * ========================================================================== */

/* Count UTF-8 characters (code points) in a string */
static size_t utf8_strlen(const char *str, size_t byte_len)
{
    size_t char_count = 0;
    const unsigned char *s = (const unsigned char *)str;
    const unsigned char *end = s + byte_len;

    while (s < end) {
        size_t seq_len;
        if ((*s & 0x80) == 0) {
            /* ASCII: 0xxxxxxx */
            seq_len = 1;
        } else if ((*s & 0xE0) == 0xC0) {
            /* 2-byte: 110xxxxx */
            seq_len = 2;
        } else if ((*s & 0xF0) == 0xE0) {
            /* 3-byte: 1110xxxx */
            seq_len = 3;
        } else if ((*s & 0xF8) == 0xF0) {
            /* 4-byte: 11110xxx */
            seq_len = 4;
        } else {
            /* Invalid UTF-8, count as single byte */
            seq_len = 1;
        }
        /* A sequence truncated at the end counts as one character */
        if (seq_len > (size_t)(end - s)) {
            seq_len = end - s;
        }
        s += seq_len;
        char_count++;
    }
    return char_count;
}

int json_schema_validate_min_length(zval *data, zend_long min_length, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_STRING) {
        return 1; /* Not applicable */
    }

    size_t len = utf8_strlen(ZSTR_VAL(Z_STR_P(data)), ZSTR_LEN(Z_STR_P(data)));

    if ((zend_long)len < min_length) {
        char msg[256];
        snprintf(msg, sizeof(msg), "String is too short (%zu < %lld)", len, (long long)min_length);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MIN_LENGTH, msg, NULL);
        return 0;
    }
    return 1;
}

int json_schema_validate_max_length(zval *data, zend_long max_length, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_STRING) {
        return 1;
    }

    size_t len = utf8_strlen(ZSTR_VAL(Z_STR_P(data)), ZSTR_LEN(Z_STR_P(data)));

    if ((zend_long)len > max_length) {
        char msg[256];
        snprintf(msg, sizeof(msg), "String is too long (%zu > %lld)", len, (long long)max_length);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MAX_LENGTH, msg, NULL);
        return 0;
    }
    return 1;
}

static pcre_cache_entry *json_schema_compile_pattern(zend_string *regex_str)
{
    return pcre_get_compiled_regex_cache(regex_str);
}

static zend_string *json_schema_build_pcre_pattern(zend_string *pattern)
{
    const char *s = ZSTR_VAL(pattern);
    size_t len = ZSTR_LEN(pattern);

    if (memchr(s, '\0', len) != NULL) {
        return NULL;
    }

    smart_str regex = {0};
    smart_str_appendc(&regex, '/');

    size_t backslashes = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '/' && (backslashes % 2) == 0) {
            smart_str_appendc(&regex, '\\');
        }
        smart_str_appendc(&regex, c);
        if (c == '\\') {
            backslashes++;
        } else {
            backslashes = 0;
        }
    }

    if ((backslashes % 2) != 0) {
        smart_str_free(&regex);
        return NULL;
    }

    smart_str_appendc(&regex, '/');
    smart_str_appendl(&regex, "uD", 2); /* UTF-8 and $ only matches end of subject */
    smart_str_0(&regex);
    return smart_str_extract(&regex);
}

int json_schema_validate_pattern(zval *data, zend_string *pattern, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_STRING) {
        return 1;
    }

    zend_string *regex_str = json_schema_build_pcre_pattern(pattern);
    pcre_cache_entry *pce = regex_str ? json_schema_compile_pattern(regex_str) : NULL;
    if (regex_str) {
        zend_string_release(regex_str);
    }

    if (!pce) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_PATTERN_MISMATCH,
            "Invalid regular expression pattern", NULL);
        return 0;
    }

    zval matches;
    ZVAL_UNDEF(&matches);

    zval retval;
    ZVAL_UNDEF(&retval);
#if PHP_VERSION_ID >= 80400
    php_pcre_match_impl(pce, Z_STR_P(data), &retval, &matches, 0, 0, 0);
#else
    php_pcre_match_impl(pce, Z_STR_P(data), &retval, &matches, 0, 0, 0, 0);
#endif

    int result = Z_TYPE(retval) == IS_LONG && Z_LVAL(retval) > 0;
    zval_ptr_dtor(&matches);
    if (!Z_ISUNDEF(retval)) {
        zval_ptr_dtor(&retval);
    }

    if (!result) {
        char msg[512];
        snprintf(msg, sizeof(msg), "String does not match pattern '%s'", ZSTR_VAL(pattern));
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_PATTERN_MISMATCH, msg, NULL);
        return 0;
    }

    return 1;
}

/* ============================================================================
 * Number Validation
 * ========================================================================== */

static double get_number_value(zval *data)
{
    if (Z_TYPE_P(data) == IS_LONG) {
        return (double)Z_LVAL_P(data);
    }
    return Z_DVAL_P(data);
}

/* Exact comparison between a 64-bit zend_long and a finite double without >2^53 precision loss */
static int compare_long_double(zend_long l, double d)
{
    if (d < (double)ZEND_LONG_MIN) {
        return 1;
    }
    if (d >= 9223372036854775808.0) {
        return -1;
    }
    double f = floor(d);
    zend_long lf = (zend_long)f;
    if (l < lf) {
        return -1;
    }
    if (l > lf) {
        return 1;
    }
    return (d > f) ? -1 : 0;
}

static int compare_numbers(zval *a, zval *b)
{
    if (Z_TYPE_P(a) == IS_LONG && Z_TYPE_P(b) == IS_LONG) {
        return (Z_LVAL_P(a) > Z_LVAL_P(b)) - (Z_LVAL_P(a) < Z_LVAL_P(b));
    }
    if (Z_TYPE_P(a) == IS_LONG && Z_TYPE_P(b) == IS_DOUBLE) {
        return compare_long_double(Z_LVAL_P(a), Z_DVAL_P(b));
    }
    if (Z_TYPE_P(a) == IS_DOUBLE && Z_TYPE_P(b) == IS_LONG) {
        return -compare_long_double(Z_LVAL_P(b), Z_DVAL_P(a));
    }
    double da = Z_DVAL_P(a);
    double db = Z_DVAL_P(b);
    return (da > db) - (da < db);
}

int json_schema_validate_minimum(zval *data, zval *minimum, zend_bool exclusive, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_LONG && Z_TYPE_P(data) != IS_DOUBLE) {
        return 1;
    }
    if (Z_TYPE_P(data) == IS_DOUBLE && !isfinite(Z_DVAL_P(data))) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MINIMUM,
            "Value is not a finite number", NULL);
        return 0;
    }
    if (Z_TYPE_P(minimum) == IS_DOUBLE && !isfinite(Z_DVAL_P(minimum))) {
        return 1;
    }

    int cmp = compare_numbers(data, minimum);
    if (exclusive ? (cmp <= 0) : (cmp < 0)) {
        char msg[256];
        if (Z_TYPE_P(data) == IS_LONG && Z_TYPE_P(minimum) == IS_LONG) {
            snprintf(msg, sizeof(msg), "Value %lld is %s minimum %lld",
                (long long)Z_LVAL_P(data), exclusive ? "not greater than" : "less than", (long long)Z_LVAL_P(minimum));
        } else {
            snprintf(msg, sizeof(msg), "Value %g is %s minimum %g",
                get_number_value(data), exclusive ? "not greater than" : "less than", get_number_value(minimum));
        }
        json_schema_context_add_error(ctx,
            exclusive ? JSON_SCHEMA_ERROR_EXCLUSIVE_MINIMUM : JSON_SCHEMA_ERROR_MINIMUM,
            msg, NULL);
        return 0;
    }
    return 1;
}

int json_schema_validate_maximum(zval *data, zval *maximum, zend_bool exclusive, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_LONG && Z_TYPE_P(data) != IS_DOUBLE) {
        return 1;
    }
    if (Z_TYPE_P(data) == IS_DOUBLE && !isfinite(Z_DVAL_P(data))) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MAXIMUM,
            "Value is not a finite number", NULL);
        return 0;
    }
    if (Z_TYPE_P(maximum) == IS_DOUBLE && !isfinite(Z_DVAL_P(maximum))) {
        return 1;
    }

    int cmp = compare_numbers(data, maximum);
    if (exclusive ? (cmp >= 0) : (cmp > 0)) {
        char msg[256];
        if (Z_TYPE_P(data) == IS_LONG && Z_TYPE_P(maximum) == IS_LONG) {
            snprintf(msg, sizeof(msg), "Value %lld is %s maximum %lld",
                (long long)Z_LVAL_P(data), exclusive ? "not less than" : "greater than", (long long)Z_LVAL_P(maximum));
        } else {
            snprintf(msg, sizeof(msg), "Value %g is %s maximum %g",
                get_number_value(data), exclusive ? "not less than" : "greater than", get_number_value(maximum));
        }
        json_schema_context_add_error(ctx,
            exclusive ? JSON_SCHEMA_ERROR_EXCLUSIVE_MAXIMUM : JSON_SCHEMA_ERROR_MAXIMUM,
            msg, NULL);
        return 0;
    }
    return 1;
}

int json_schema_validate_multiple_of(zval *data, zval *multiple_of, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_LONG && Z_TYPE_P(data) != IS_DOUBLE) {
        return 1;
    }
    if (Z_TYPE_P(data) == IS_DOUBLE && !isfinite(Z_DVAL_P(data))) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MULTIPLE_OF,
            "Value is not a finite number", NULL);
        return 0;
    }
    if (Z_TYPE_P(data) == IS_LONG && Z_TYPE_P(multiple_of) == IS_LONG) {
        zend_long iv = Z_LVAL_P(data), im = Z_LVAL_P(multiple_of);
        if (im == 0 || im == 1 || im == -1) {
            return 1;
        }
        if (iv % im != 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Value %lld is not a multiple of %lld",
                (long long)iv, (long long)im);
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MULTIPLE_OF, msg, NULL);
            return 0;
        }
        return 1;
    }

    double value = get_number_value(data);
    double divisor = get_number_value(multiple_of);

    if (divisor == 0) {
        return 1;
    }

    double quotient = value / divisor;
    double rounded = round(quotient);

    if (!isfinite(quotient) || !isfinite(rounded) || fabs(quotient - rounded) > 1e-10) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Value %g is not a multiple of %g", value, divisor);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MULTIPLE_OF, msg, NULL);
        return 0;
    }
    return 1;
}

/* ============================================================================
 * Array Validation
 * ========================================================================== */

int json_schema_validate_min_items(zval *data, zend_long min_items, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_ARRAY) {
        return 1;
    }

    zend_long count = zend_hash_num_elements(Z_ARRVAL_P(data));
    if (count < min_items) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Array has too few items (%lld < %lld)",
            (long long)count, (long long)min_items);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MIN_ITEMS, msg, NULL);
        return 0;
    }
    return 1;
}

int json_schema_validate_max_items(zval *data, zend_long max_items, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_ARRAY) {
        return 1;
    }

    zend_long count = zend_hash_num_elements(Z_ARRVAL_P(data));
    if (count > max_items) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Array has too many items (%lld > %lld)",
            (long long)count, (long long)max_items);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MAX_ITEMS, msg, NULL);
        return 0;
    }
    return 1;
}

int json_schema_validate_unique_items(zval *data, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_ARRAY) {
        return 1;
    }

    HashTable *arr = Z_ARRVAL_P(data);
    zend_ulong count = zend_hash_num_elements(arr);

    if (count <= 1) {
        return 1;
    }

    /* Use hash table for O(n) average case instead of O(n²) */
    HashTable buckets;
    zend_hash_init(&buckets, count, NULL, NULL, 0);

    /* Parallel arrays for items and their hashes */
    zval **items = emalloc(count * sizeof(zval *));
    zend_ulong *hashes = emalloc(count * sizeof(zend_ulong));

    zval *item;
    zend_ulong idx = 0;
    int result = 1;

    ZEND_HASH_FOREACH_VAL(arr, item) {
        int too_deep = 0;
        zend_ulong h = json_schema_value_hash(item, 0, &too_deep);
        if (too_deep) {
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_UNIQUE_ITEMS, COMPARE_DEPTH_EXCEEDED, NULL);
            result = keep_fatal_error(ctx);
            goto done;
        }
        hashes[idx] = h;
        items[idx] = item;

        zval *existing_idx_zv = zend_hash_index_find(&buckets, h);
        if (existing_idx_zv) {
            /* Scan previous items with the same hash */
            for (zend_ulong j = 0; j < idx; j++) {
                if (hashes[j] != h) {
                    continue;
                }
                int equal = json_schema_values_equal(items[j], item, 0);
                if (equal == -1) {
                    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_UNIQUE_ITEMS, COMPARE_DEPTH_EXCEEDED, NULL);
                    result = keep_fatal_error(ctx);
                    goto done;
                }
                if (equal) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "Array contains duplicate items at indices %llu and %llu",
                             (unsigned long long)j, (unsigned long long)idx);
                    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_UNIQUE_ITEMS, msg, NULL);
                    result = 0;
                    goto done;
                }
            }
        } else {
            zval new_idx_zv;
            ZVAL_LONG(&new_idx_zv, idx);
            zend_hash_index_add(&buckets, h, &new_idx_zv);
        }

        idx++;
    } ZEND_HASH_FOREACH_END();

done:
    efree(items);
    efree(hashes);
    zend_hash_destroy(&buckets);
    return result;
}

int json_schema_validate_contains(zval *data, zval *contains_schema, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_ARRAY) {
        return 1;
    }

    zval *item;
    int original_error_count = ctx->error_count;

    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(data), item) {
        int errors_before = ctx->error_count;
        validate_against_schema(item, contains_schema, ctx);

        if (ctx->error_count == errors_before) {
            /* Truncate errors to original count since we found a match */
            json_schema_context_truncate_errors(ctx, original_error_count);
            return 1;
        }
    } ZEND_HASH_FOREACH_END();

    /* Truncate errors and add contains error */
    json_schema_context_truncate_errors(ctx, original_error_count);
    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_CONTAINS,
        "Array does not contain any item matching the schema", NULL);
    return 0;
}

/* ============================================================================
 * Object Validation
 * ========================================================================== */

int json_schema_validate_min_properties(zval *data, zend_long min_props, json_schema_context *ctx)
{
    ZVAL_DEREF(data);
    if (Z_TYPE_P(data) != IS_ARRAY && Z_TYPE_P(data) != IS_OBJECT) {
        return 1;
    }

    zend_long count;
    if (Z_TYPE_P(data) == IS_ARRAY) {
        count = zend_hash_num_elements(Z_ARRVAL_P(data));
    } else {
        HashTable *ht = get_object_properties_ht(data);
        count = (zend_long)count_defined_members(data, ht);
    }

    if (count < min_props) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Object has too few properties (%lld < %lld)",
            (long long)count, (long long)min_props);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MIN_PROPERTIES, msg, NULL);
        return 0;
    }
    return 1;
}

int json_schema_validate_max_properties(zval *data, zend_long max_props, json_schema_context *ctx)
{
    ZVAL_DEREF(data);
    if (Z_TYPE_P(data) != IS_ARRAY && Z_TYPE_P(data) != IS_OBJECT) {
        return 1;
    }

    zend_long count;
    if (Z_TYPE_P(data) == IS_ARRAY) {
        count = zend_hash_num_elements(Z_ARRVAL_P(data));
    } else {
        HashTable *ht = get_object_properties_ht(data);
        count = (zend_long)count_defined_members(data, ht);
    }

    if (count > max_props) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Object has too many properties (%lld > %lld)",
            (long long)count, (long long)max_props);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_MAX_PROPERTIES, msg, NULL);
        return 0;
    }
    return 1;
}

/* PHP arrays store numeric-string keys such as "0" as integers; object property tables keep them as strings */
static int has_property(zval *data, zend_string *name)
{
    ZVAL_DEREF(data);
    if (Z_TYPE_P(data) == IS_ARRAY) {
        return zend_symtable_exists(Z_ARRVAL_P(data), name);
    }
    if (Z_TYPE_P(data) == IS_OBJECT) {
        if (ZSTR_LEN(name) > 0 && ZSTR_VAL(name)[0] == '\0') {
            return 0;
        }
        HashTable *ht = get_object_properties_ht(data);
        if (!ht) {
            return 0;
        }
        return resolve_member_zval(zend_hash_find(ht, name)) != NULL;
    }
    return 0;
}

static zend_string *property_name(zend_string *key, zend_ulong idx)
{
    return key ? zend_string_copy(key) : zend_long_to_str((zend_long)idx);
}

int json_schema_validate_required(zval *data, zval *required, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_ARRAY && Z_TYPE_P(data) != IS_OBJECT) {
        return 1;
    }
    if (Z_TYPE_P(required) != IS_ARRAY) {
        return 1;
    }

    zval *prop_name;
    int valid = 1;

    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(required), prop_name) {
        if (Z_TYPE_P(prop_name) != IS_STRING) {
            continue;
        }

        if (!has_property(data, Z_STR_P(prop_name))) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Required property '%s' is missing", Z_STRVAL_P(prop_name));
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_REQUIRED_PROPERTY, msg, Z_STRVAL_P(prop_name));
            valid = 0;
        }
    } ZEND_HASH_FOREACH_END();

    return valid;
}

int json_schema_validate_property_names(zval *data, zval *property_names_schema, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_ARRAY && Z_TYPE_P(data) != IS_OBJECT) {
        return 1;
    }

    ZVAL_DEREF(data);
    HashTable *obj = (Z_TYPE_P(data) == IS_ARRAY) ? Z_ARRVAL_P(data) : get_object_properties_ht(data);
    if (!obj) {
        return 1;
    }
    zend_string *raw_key;
    zend_ulong idx;
    zval *prop_value;
    int valid = 1;

    ZEND_HASH_FOREACH_KEY_VAL_IND(obj, idx, raw_key, prop_value) {
        if (Z_TYPE_P(prop_value) == IS_UNDEF || is_mangled_non_public_key(data, raw_key)) {
            continue;
        }
        zend_string *key = property_name(raw_key, idx);
        zval key_val;
        /* Type coercion may replace key_val, so the message keeps its own reference */
        ZVAL_STR_COPY(&key_val, key);

        int errors_before = ctx->error_count;
        validate_against_schema(&key_val, property_names_schema, ctx);

        if (ctx->error_count > errors_before) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Property name '%s' does not match schema", ZSTR_VAL(key));
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_PROPERTY_NAMES, msg, ZSTR_VAL(key));
            valid = 0;
        }

        zval_ptr_dtor(&key_val);
        zend_string_release(key);
    } ZEND_HASH_FOREACH_END();

    return valid;
}

/* Forward declaration */
static int validate_against_schema(zval *data, zval *schema, json_schema_context *ctx);

static int validate_dependency(zval *data, zend_string *dep_key, zval *dep_value, json_schema_context *ctx)
{
    if (!has_property(data, dep_key)) {
        return 1;
    }

    if (Z_TYPE_P(dep_value) == IS_TRUE) {
        return 1;
    }
    if (Z_TYPE_P(dep_value) == IS_FALSE) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Dependency failed: '%s' has false schema",
            ZSTR_VAL(dep_key));
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_REQUIRED_PROPERTY, msg, NULL);
        return 0;
    }
    if (Z_TYPE_P(dep_value) != IS_ARRAY) {
        return invalid_schema_error(dep_value, ctx);
    }

    /* Dependency can be an array of required properties or a schema */
    if (is_schema_object_array(dep_value) || !zend_array_is_list(Z_ARRVAL_P(dep_value))) {
        return validate_against_schema(data, dep_value, ctx);
    }
    zval *first = zend_hash_index_find(Z_ARRVAL_P(dep_value), 0);
    if (!first || Z_TYPE_P(first) != IS_STRING) {
        return validate_against_schema(data, dep_value, ctx);
    }

    int valid = 1;
    zval *required_prop;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(dep_value), required_prop) {
        if (Z_TYPE_P(required_prop) != IS_STRING) continue;

        if (!has_property(data, Z_STR_P(required_prop))) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Dependency failed: '%s' requires '%s'",
                ZSTR_VAL(dep_key), Z_STRVAL_P(required_prop));
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_REQUIRED_PROPERTY, msg,
                Z_STRVAL_P(required_prop));
            valid = 0;
        }
    } ZEND_HASH_FOREACH_END();

    return valid;
}

/* Dependencies validation */
int json_schema_validate_dependencies(zval *data, zval *dependencies, json_schema_context *ctx)
{
    if (!json_schema_is_type(data, "object")) {
        return 1;
    }
    if (Z_TYPE_P(dependencies) != IS_ARRAY) {
        return 1;
    }

    zend_string *raw_key;
    zend_ulong idx;
    zval *dep_value;
    int valid = 1;

    ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(dependencies), idx, raw_key, dep_value) {
        if (is_schema_marker_key(raw_key)) {
            continue;
        }
        zend_string *dep_key = property_name(raw_key, idx);
        if (!validate_dependency(data, dep_key, dep_value, ctx)) {
            valid = 0;
        }
        zend_string_release(dep_key);
    } ZEND_HASH_FOREACH_END();

    return valid;
}

/* ============================================================================
 * Enum and Const Validation
 * ========================================================================== */

int json_schema_validate_enum(zval *data, zval *enum_values, json_schema_context *ctx)
{
    if (Z_TYPE_P(enum_values) != IS_ARRAY) {
        return 1;
    }

    zval *enum_val;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(enum_values), enum_val) {
        int equal = json_schema_values_equal(data, enum_val, 0);
        if (equal == 1) {
            return 1;
        }
        if (equal == -1) {
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ENUM_MISMATCH,
                COMPARE_DEPTH_EXCEEDED, NULL);
            return keep_fatal_error(ctx);
        }
    } ZEND_HASH_FOREACH_END();

    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ENUM_MISMATCH,
        "Value is not one of the allowed enum values", NULL);
    return 0;
}

int json_schema_validate_const(zval *data, zval *const_value, json_schema_context *ctx)
{
    int equal = json_schema_values_equal(data, const_value, 0);
    if (equal == -1) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_CONST_MISMATCH,
            COMPARE_DEPTH_EXCEEDED, NULL);
        return keep_fatal_error(ctx);
    }
    if (equal != 1) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_CONST_MISMATCH,
            "Value does not match const", NULL);
        return 0;
    }
    return 1;
}

/* ============================================================================
 * Format Validation (Draft-04, Draft-06, Draft-07)
 * ========================================================================== */

static int str_has_nul(const char *str, size_t len)
{
    return memchr(str, '\0', len) != NULL;
}

static int validate_format_ipv4(const char *str, size_t len);
static int validate_format_ipv6(const char *str, size_t len);

static int is_digit_range(const char *s, size_t start, size_t count)
{
    for (size_t i = start; i < start + count; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static int parse_uint_range(const char *s, size_t start, size_t count, int min, int max, int *out)
{
    if (!is_digit_range(s, start, count)) {
        return 0;
    }
    int value = 0;
    for (size_t i = start; i < start + count; i++) {
        value = value * 10 + (s[i] - '0');
    }
    if (value < min || value > max) {
        return 0;
    }
    *out = value;
    return 1;
}

static int validate_hostname_label(const char *label, size_t label_len)
{
    if (label_len == 0 || label_len > 63 || label[0] == '-' || label[label_len - 1] == '-') {
        return 0;
    }
    for (size_t i = 0; i < label_len; i++) {
        unsigned char c = (unsigned char)label[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-')) {
            return 0;
        }
    }
    if (label_len >= 4 && label[2] == '-' && label[3] == '-') {
        /* RFC 5891 §4.2.3.1: "--" in positions 3-4 is reserved for ACE ("xn--") labels */
        int is_xn = (label[0] == 'x' || label[0] == 'X') && (label[1] == 'n' || label[1] == 'N');
        if (!is_xn || label_len == 4) {
            return 0;
        }
        const char *last_dash = NULL;
        for (size_t i = 4; i < label_len; i++) {
            if (label[i] == '-') {
                last_dash = label + i;
            }
        }
        if (last_dash) {
            size_t basic_len = (size_t)(last_dash - (label + 4));
            if (basic_len >= 4 && label[6] == '-' && label[7] == '-') {
                return 0;
            }
        }
    }
    return 1;
}

static int validate_hostname_len(const char *str, size_t len)
{
    if (len == 0 || len > 253) {
        return 0;
    }
    if (str[0] == '.' || str[len - 1] == '.') {
        return 0;
    }
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || str[i] == '.') {
            if (!validate_hostname_label(str + start, i - start)) {
                return 0;
            }
            start = i + 1;
        }
    }
    return 1;
}

static int validate_format_email(const char *str, size_t len)
{
    if (len == 0 || str_has_nul(str, len)) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)str[i];
        if (c <= 0x20 || c == 0x7f) {
            return 0;
        }
    }

    const char *at = memchr(str, '@', len);
    if (!at || at == str || at == str + len - 1) {
        return 0;
    }
    if (memchr(at + 1, '@', (size_t)(str + len - (at + 1))) != NULL) {
        return 0;
    }

    size_t local_len = (size_t)(at - str);
    if (local_len == 0 || local_len > 64) {
        return 0;
    }
    const char *local = str;
    if (local[0] == '"') {
        if (local[local_len - 1] != '"' || local_len < 2) {
            return 0;
        }
        for (size_t i = 1; i + 1 < local_len; i++) {
            unsigned char c = (unsigned char)local[i];
            if (c == '\\') {
                if (i + 2 >= local_len) {
                    return 0;
                }
                i++;
            } else if (c == '"') {
                return 0;
            }
        }
    } else {
        if (local[0] == '.' || local[local_len - 1] == '.') {
            return 0;
        }
        for (size_t i = 1; i < local_len; i++) {
            if (local[i] == '.' && local[i - 1] == '.') {
                return 0;
            }
        }
        for (size_t i = 0; i < local_len; i++) {
            unsigned char c = (unsigned char)local[i];
            if (!(isalnum(c) || strchr("!#$%&'*+-/=?^_`{|}~.", c) != NULL)) {
                return 0;
            }
        }
    }

    const char *domain = at + 1;
    size_t domain_len = len - local_len - 1;
    if (domain[0] == '[' && domain[domain_len - 1] == ']') {
        if (domain_len < 3) {
            return 0;
        }
        char inner[256];
        size_t inner_len = domain_len - 2;
        if (inner_len >= sizeof(inner)) {
            return 0;
        }
        memcpy(inner, domain + 1, inner_len);
        inner[inner_len] = '\0';
        if (strncmp(inner, "IPv6:", 5) == 0) {
            return validate_format_ipv6(inner + 5, inner_len - 5);
        }
        return validate_format_ipv4(inner, inner_len);
    }
    return validate_hostname_len(domain, domain_len);
}

static int validate_uri_reference_common(const char *str, size_t len, int require_scheme)
{
    if (str_has_nul(str, len)) {
        return 0;
    }
    int seen_hash = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)str[i];
        if (c <= 0x20 || c == 0x7f) {
            return 0;
        }
        if (c >= 0x80) {
            return 0;
        }
        if (c == '#') {
            if (seen_hash) {
                return 0;
            }
            seen_hash = 1;
        }
        if (strchr("\"<>\\^`{|}", c) != NULL) {
            return 0;
        }
        if (c == '[' || c == ']') {
            if (c == ']') {
                return 0;
            }
            const char *close = memchr(str + i + 1, ']', len - i - 1);
            if (!close || close == str + i + 1) {
                return 0;
            }
            size_t inner_len = (size_t)(close - (str + i + 1));
            const char *inner = str + i + 1;
            int valid_literal = (inner_len >= 3 && inner[0] == 'v' &&
                                 isxdigit((unsigned char)inner[1]) && inner[2] == '.');
            if (!valid_literal) {
                zend_string *tmp = zend_string_init(inner, inner_len, 0);
                unsigned char addr[16];
                valid_literal = inet_pton(AF_INET6, ZSTR_VAL(tmp), addr) == 1;
                zend_string_release(tmp);
            }
            if (!valid_literal) {
                return 0;
            }
            i = (size_t)(close - str);
        }
        if (c == '%') {
            if (i + 2 >= len ||
                !isxdigit((unsigned char)str[i + 1]) ||
                !isxdigit((unsigned char)str[i + 2])) {
                return 0;
            }
            i += 2;
        }
    }

    int has_scheme = 0;
    if (len > 0 && isalpha((unsigned char)str[0])) {
        size_t i = 1;
        while (i < len && (isalnum((unsigned char)str[i]) || str[i] == '+' || str[i] == '-' || str[i] == '.')) {
            i++;
        }
        if (i < len && str[i] == ':') {
            has_scheme = 1;
            if (i + 1 < len && str[i + 1] == '/' && (i + 2 >= len || str[i + 2] != '/')) {
                /* "scheme:/path" is valid; "scheme://" also valid. Nothing to reject here. */
            }
        } else if (require_scheme) {
            return 0;
        }
    } else if (require_scheme) {
        return 0;
    }

    if (require_scheme && !has_scheme) {
        return 0;
    }
    return 1;
}

static int validate_format_uri(const char *str, size_t len)
{
    return validate_uri_reference_common(str, len, 1);
}

static int validate_format_uri_reference(const char *str, size_t len)
{
    return validate_uri_reference_common(str, len, 0);
}

static int validate_format_date(const char *str, size_t len)
{
    if (len != 10 || str[4] != '-' || str[7] != '-') {
        return 0;
    }
    int year, month, day;
    if (!parse_uint_range(str, 0, 4, 0, 9999, &year) ||
        !parse_uint_range(str, 5, 2, 1, 12, &month) ||
        !parse_uint_range(str, 8, 2, 1, 31, &day)) {
        return 0;
    }
    static const int days_in_month[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = days_in_month[month - 1];
    if (month == 2) {
        int leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
        if (leap) {
            max_day = 29;
        }
    }
    return day <= max_day;
}

static int validate_format_time(const char *str, size_t len)
{
    if (len < 9 || str[2] != ':' || str[5] != ':') {
        return 0;
    }
    int hour, minute, second;
    if (!parse_uint_range(str, 0, 2, 0, 23, &hour) ||
        !parse_uint_range(str, 3, 2, 0, 59, &minute) ||
        !parse_uint_range(str, 6, 2, 0, 60, &second)) {
        return 0;
    }

    size_t i = 8;
    if (i < len && str[i] == '.') {
        i++;
        size_t start = i;
        while (i < len && str[i] >= '0' && str[i] <= '9') {
            i++;
        }
        if (i == start) {
            return 0;
        }
    }
    if (i >= len) {
        return 0;
    }
    int offset_minutes = 0;
    if (str[i] == 'Z' || str[i] == 'z') {
        if (i + 1 != len) {
            return 0;
        }
    } else {
        if (str[i] != '+' && str[i] != '-') {
            return 0;
        }
        if (i + 6 != len || str[i + 3] != ':') {
            return 0;
        }
        int off_hour, off_min;
        if (!parse_uint_range(str, i + 1, 2, 0, 23, &off_hour) ||
            !parse_uint_range(str, i + 4, 2, 0, 59, &off_min)) {
            return 0;
        }
        offset_minutes = off_hour * 60 + off_min;
        if (str[i] == '-') {
            offset_minutes = -offset_minutes;
        }
    }

    if (second == 60) {
        int utc_minutes = (hour * 60 + minute - offset_minutes) % (24 * 60);
        if (utc_minutes < 0) {
            utc_minutes += 24 * 60;
        }
        if (utc_minutes != 23 * 60 + 59) {
            return 0;
        }
    }
    return 1;
}

static int validate_format_datetime(const char *str, size_t len)
{
    if (len < 20) {
        return 0;
    }
    const char *t = memchr(str, 'T', len);
    if (!t) {
        t = memchr(str, 't', len);
    }
    if (!t) {
        return 0;
    }
    size_t date_len = (size_t)(t - str);
    size_t time_len = len - date_len - 1;
    return validate_format_date(str, date_len) && validate_format_time(t + 1, time_len);
}

static int validate_format_ipv4(const char *str, size_t len)
{
    if (len == 0 || len > 15 || str_has_nul(str, len)) {
        return 0;
    }
    int parts = 0;
    size_t i = 0;
    while (i <= len) {
        size_t start = i;
        while (i < len && str[i] != '.') {
            if (str[i] < '0' || str[i] > '9') {
                return 0;
            }
            i++;
        }
        size_t part_len = i - start;
        if (part_len == 0 || part_len > 3) {
            return 0;
        }
        if (part_len > 1 && str[start] == '0') {
            return 0;
        }
        int value = 0;
        for (size_t j = start; j < i; j++) {
            value = value * 10 + (str[j] - '0');
        }
        if (value > 255) {
            return 0;
        }
        parts++;
        if (i == len) {
            break;
        }
        i++;
        if (parts > 3) {
            return 0;
        }
    }
    return parts == 4;
}

static int validate_format_ipv6(const char *str, size_t len)
{
    if (len == 0 || len > 45 || str_has_nul(str, len) || memchr(str, '%', len) != NULL) {
        return 0;
    }
    unsigned char addr[16];
    zend_string *copy = zend_string_init(str, len, 0);
    int ok = inet_pton(AF_INET6, ZSTR_VAL(copy), addr) == 1;
    zend_string_release(copy);
    return ok;
}

static int validate_format_hostname(const char *str, size_t len)
{
    if (str_has_nul(str, len)) {
        return 0;
    }
    return validate_hostname_len(str, len);
}

static int validate_format_uuid(const char *str, size_t len)
{
    if (len != 36) return 0;
    if (str[8] != '-' || str[13] != '-' || str[18] != '-' || str[23] != '-') return 0;

    for (size_t i = 0; i < len; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) continue;
        char c = str[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return 0;
        }
    }

    return 1;
}

int json_schema_validate_format(zval *data, zend_string *format, json_schema_context *ctx)
{
    if (Z_TYPE_P(data) != IS_STRING) {
        return 1;
    }

    const char *str = Z_STRVAL_P(data);
    size_t len = Z_STRLEN_P(data);
    int valid = 1;

    if (zend_string_equals_literal(format, "email")) {
        valid = validate_format_email(str, len);
    } else if (zend_string_equals_literal(format, "uri")) {
        valid = validate_format_uri(str, len);
    } else if (zend_string_equals_literal(format, "uri-reference")) {
        valid = validate_format_uri_reference(str, len);
    } else if (zend_string_equals_literal(format, "date")) {
        valid = validate_format_date(str, len);
    } else if (zend_string_equals_literal(format, "time")) {
        valid = validate_format_time(str, len);
    } else if (zend_string_equals_literal(format, "date-time")) {
        valid = validate_format_datetime(str, len);
    } else if (zend_string_equals_literal(format, "ipv4")) {
        valid = validate_format_ipv4(str, len);
    } else if (zend_string_equals_literal(format, "ipv6")) {
        valid = validate_format_ipv6(str, len);
    } else if (zend_string_equals_literal(format, "hostname")) {
        valid = validate_format_hostname(str, len);
    } else if (zend_string_equals_literal(format, "uuid")) {
        valid = validate_format_uuid(str, len);
    }
    /* Unknown formats are considered valid */

    if (!valid) {
        char msg[256];
        snprintf(msg, sizeof(msg), "String does not match format '%s'", ZSTR_VAL(format));
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_FORMAT, msg, NULL);
        return 0;
    }

    return 1;
}

/* ============================================================================
 * Combinators (allOf, anyOf, oneOf, not)
 * ========================================================================== */

int json_schema_validate_all_of(zval *data, zval *schemas, json_schema_context *ctx)
{
    if (Z_TYPE_P(schemas) != IS_ARRAY) {
        return invalid_schema_error(schemas, ctx);
    }

    zval *schema;
    int valid = 1;

    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(schemas), schema) {
        if (!validate_against_schema(data, schema, ctx)) {
            valid = 0;
        }
    } ZEND_HASH_FOREACH_END();

    if (!valid) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ALL_OF,
            "Value does not match all schemas in allOf", NULL);
    }

    return valid;
}

int json_schema_validate_any_of(zval *data, zval *schemas, json_schema_context *ctx)
{
    if (Z_TYPE_P(schemas) != IS_ARRAY) {
        return invalid_schema_error(schemas, ctx);
    }

    zval *schema;
    int original_error_count = ctx->error_count;

    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(schemas), schema) {
        int errors_before = ctx->error_count;
        validate_against_schema(data, schema, ctx);

        if (ctx->error_count == errors_before) {
            /* Truncate errors to original count since we found a match */
            json_schema_context_truncate_errors(ctx, original_error_count);
            return 1;
        }
    } ZEND_HASH_FOREACH_END();

    /* Truncate errors and add anyOf error */
    json_schema_context_truncate_errors(ctx, original_error_count);
    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ANY_OF,
        "Value does not match any schema in anyOf", NULL);
    return 0;
}

int json_schema_validate_one_of(zval *data, zval *schemas, json_schema_context *ctx)
{
    if (Z_TYPE_P(schemas) != IS_ARRAY) {
        return invalid_schema_error(schemas, ctx);
    }

    zval *schema;
    int match_count = 0;
    int original_error_count = ctx->error_count;

    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(schemas), schema) {
        int errors_before = ctx->error_count;
        validate_against_schema(data, schema, ctx);

        if (ctx->error_count == errors_before) {
            match_count++;
        }
    } ZEND_HASH_FOREACH_END();

    /* Truncate errors to original count */
    json_schema_context_truncate_errors(ctx, original_error_count);

    if (match_count != 1) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Value matches %d schemas but should match exactly 1 in oneOf", match_count);
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ONE_OF, msg, NULL);
        return 0;
    }

    return 1;
}

int json_schema_validate_not(zval *data, zval *schema, json_schema_context *ctx)
{
    int original_error_count = ctx->error_count;
    validate_against_schema(data, schema, ctx);

    if (ctx->error_count == original_error_count) {
        /* Validation passed, which means NOT failed */
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_NOT,
            "Value matches schema in 'not'", NULL);
        return 0;
    }

    /* Truncate errors since validation should fail */
    json_schema_context_truncate_errors(ctx, original_error_count);
    return 1;
}

int json_schema_validate_if_then_else(zval *data, zval *if_schema, zval *then_schema, zval *else_schema, json_schema_context *ctx)
{
    int original_error_count = ctx->error_count;
    validate_against_schema(data, if_schema, ctx);

    int if_passed = (ctx->error_count == original_error_count);
    json_schema_context_truncate_errors(ctx, original_error_count);

    if (if_passed) {
        if (then_schema) {
            if (!validate_against_schema(data, then_schema, ctx)) {
                json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_IF_THEN_ELSE,
                    "Value matches 'if' but does not match 'then'", NULL);
                return 0;
            }
        }
    } else {
        if (else_schema) {
            if (!validate_against_schema(data, else_schema, ctx)) {
                json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_IF_THEN_ELSE,
                    "Value does not match 'if' and does not match 'else'", NULL);
                return 0;
            }
        }
    }

    return 1;
}

/* ============================================================================
 * $ref Resolution
 * ========================================================================== */

/*
 * Resolve a JSON Pointer within a JSON value.
 * pointer should include the leading "/" (e.g., "/definitions/Foo" for "#/definitions/Foo")
 * Returns NULL if resolution fails.
 */
static int parse_pointer_array_index(const char *str, size_t len, zend_ulong *out)
{
    if (len == 0) {
        return 0;
    }
    if (str[0] == '0') {
        if (len == 1) {
            *out = 0;
            return 1;
        }
        return 0;
    }
    if (str[0] < '1' || str[0] > '9') {
        return 0;
    }
    zend_ulong value = 0;
    for (size_t i = 0; i < len; i++) {
        if (str[i] < '0' || str[i] > '9') {
            return 0;
        }
        zend_ulong digit = (zend_ulong)(str[i] - '0');
        if (value > (ZEND_ULONG_MAX - digit) / 10) {
            return 0;
        }
        value = value * 10 + digit;
    }
    *out = value;
    return 1;
}

static zval *resolve_json_pointer(zval *root, const char *pointer)
{
    if (!root || !pointer) {
        return NULL;
    }

    if (*pointer == '\0') {
        return root;
    }

    if (*pointer != '/') {
        return NULL;
    }

    zval *current = root;
    const char *ptr = pointer + 1;

    while (1) {
        const char *slash = strchr(ptr, '/');
        size_t segment_len = slash ? (size_t)(slash - ptr) : strlen(ptr);

        char *segment = emalloc(segment_len + 1);

        /* Decode percent-encoding first, then JSON Pointer escapes */
        const char *src = ptr;
        const char *end = ptr + segment_len;
        char *dst = segment;
        while (src < end) {
            if (*src == '%' && (end - src) >= 3 &&
                isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
                int high = (src[1] >= 'a') ? (src[1] - 'a' + 10) : ((src[1] >= 'A') ? (src[1] - 'A' + 10) : (src[1] - '0'));
                int low = (src[2] >= 'a') ? (src[2] - 'a' + 10) : ((src[2] >= 'A') ? (src[2] - 'A' + 10) : (src[2] - '0'));
                *dst++ = (char)((high << 4) | low);
                src += 3;
            } else {
                *dst++ = *src++;
            }
        }
        size_t decoded_len = (size_t)(dst - segment);

        /* Decode JSON Pointer escapes (~0 = ~, ~1 = /) */
        src = segment;
        dst = segment;
        while (src < segment + decoded_len) {
            if (*src == '~' && (src + 1) < segment + decoded_len) {
                if (src[1] == '0') {
                    *dst++ = '~';
                    src += 2;
                } else if (src[1] == '1') {
                    *dst++ = '/';
                    src += 2;
                } else {
                    *dst++ = *src++;
                }
            } else {
                *dst++ = *src++;
            }
        }
        decoded_len = (size_t)(dst - segment);
        segment[decoded_len] = '\0';

        if (Z_TYPE_P(current) == IS_ARRAY) {
            if (decoded_len == JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN &&
                memcmp(segment, json_schema_empty_object_key, JSON_SCHEMA_EMPTY_OBJECT_KEY_LEN) == 0) {
                efree(segment);
                return NULL;
            }
            HashTable *ht = Z_ARRVAL_P(current);
            zval *next = zend_hash_str_find(ht, segment, decoded_len);
            if (!next) {
                zend_ulong idx;
                if (parse_pointer_array_index(segment, decoded_len, &idx)) {
                    next = zend_hash_index_find(ht, idx);
                }
            }
            efree(segment);
            if (!next) {
                return NULL;
            }
            current = next;
        } else {
            efree(segment);
            return NULL;
        }

        if (!slash) {
            break;
        }
        ptr = slash + 1;
    }

    return current;
}

static zval *schema_find_id(json_schema_context *ctx, zval *schema)
{
    if (Z_TYPE_P(schema) != IS_ARRAY) {
        return NULL;
    }

    if (ctx->draft == JSON_SCHEMA_DRAFT_04) {
        return zend_hash_str_find(Z_ARRVAL_P(schema), "id", 2);
    }

    if (ctx->draft == JSON_SCHEMA_DRAFT_06 || ctx->draft == JSON_SCHEMA_DRAFT_07) {
        return zend_hash_str_find(Z_ARRVAL_P(schema), "$id", 3);
    }

    zval *id = zend_hash_str_find(Z_ARRVAL_P(schema), "$id", 3);
    if (!id) {
        id = zend_hash_str_find(Z_ARRVAL_P(schema), "id", 2);
    }
    return id;
}

static void detect_draft_from_schema(json_schema_context *ctx, zval *schema)
{
    if (ctx->draft != JSON_SCHEMA_DRAFT_AUTO || Z_TYPE_P(schema) != IS_ARRAY) {
        return;
    }

    zval *schema_uri = zend_hash_str_find(Z_ARRVAL_P(schema), "$schema", 7);
    if (!schema_uri || Z_TYPE_P(schema_uri) != IS_STRING) {
        return;
    }

    if (strstr(Z_STRVAL_P(schema_uri), "draft-04")) {
        ctx->draft = JSON_SCHEMA_DRAFT_04;
    } else if (strstr(Z_STRVAL_P(schema_uri), "draft-06")) {
        ctx->draft = JSON_SCHEMA_DRAFT_06;
    } else if (strstr(Z_STRVAL_P(schema_uri), "draft-07")) {
        ctx->draft = JSON_SCHEMA_DRAFT_07;
    }
}

static void json_schema_context_index_schema_child(json_schema_context *ctx, zval *schema, zend_string *base_uri, int depth)
{
    if (!schema) {
        return;
    }

    if (Z_TYPE_P(schema) == IS_ARRAY || Z_TYPE_P(schema) == IS_TRUE || Z_TYPE_P(schema) == IS_FALSE) {
        json_schema_context_index_schema(ctx, schema, base_uri, 0, depth + 1);
    }
}

static void json_schema_context_index_schema_map_values(json_schema_context *ctx, zval *schemas, zend_string *base_uri, int depth)
{
    if (!schemas || Z_TYPE_P(schemas) != IS_ARRAY) {
        return;
    }

    zval *schema;
    zend_string *key;
    ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(schemas), key, schema) {
        if (is_schema_marker_key(key)) {
            continue;
        }
        json_schema_context_index_schema_child(ctx, schema, base_uri, depth);
    } ZEND_HASH_FOREACH_END();
}

static void json_schema_context_index_schema_array_or_schema(json_schema_context *ctx, zval *schemas, zend_string *base_uri, int depth)
{
    if (!schemas) {
        return;
    }

    if (Z_TYPE_P(schemas) != IS_ARRAY) {
        json_schema_context_index_schema_child(ctx, schemas, base_uri, depth);
        return;
    }

    if (!is_schema_object_array(schemas) && zend_array_is_list(Z_ARRVAL_P(schemas))) {
        json_schema_context_index_schema_map_values(ctx, schemas, base_uri, depth);
        return;
    }

    json_schema_context_index_schema_child(ctx, schemas, base_uri, depth);
}

static void json_schema_context_index_dependencies(json_schema_context *ctx, zval *dependencies, zend_string *base_uri, int depth)
{
    if (!dependencies || Z_TYPE_P(dependencies) != IS_ARRAY) {
        return;
    }

    zval *dependency;
    zend_string *dep_key;
    ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(dependencies), dep_key, dependency) {
        if (is_schema_marker_key(dep_key)) {
            continue;
        }
        if (Z_TYPE_P(dependency) == IS_ARRAY &&
            !is_schema_object_array(dependency) &&
            zend_array_is_list(Z_ARRVAL_P(dependency))) {
            zval *first = zend_hash_index_find(Z_ARRVAL_P(dependency), 0);
            if (first && Z_TYPE_P(first) == IS_STRING) {
                continue;
            }
        }
        json_schema_context_index_schema_child(ctx, dependency, base_uri, depth);
    } ZEND_HASH_FOREACH_END();
}

static void json_schema_context_index_schema(json_schema_context *ctx, zval *schema, zend_string *base_uri, int is_document_root, int depth)
{
    if (!schema || depth > JSON_SCHEMA_MAX_DEPTH) {
        return;
    }

    zend_string *current_base = base_uri ? zend_string_copy(base_uri) : json_schema_empty_string();

    registry_set_schema_base(ctx, schema, current_base);
    if (is_document_root) {
        zend_string *doc_uri = uri_without_fragment(current_base);
        registry_set_uri(ctx, doc_uri, schema);
        zend_string_release(doc_uri);
    }

    if (Z_TYPE_P(schema) == IS_TRUE || Z_TYPE_P(schema) == IS_FALSE) {
        zend_string_release(current_base);
        return;
    }

    if (Z_TYPE_P(schema) != IS_ARRAY) {
        zend_string_release(current_base);
        return;
    }

    HashTable *ht = Z_ARRVAL_P(schema);
    zval *ref = zend_hash_str_find(ht, "$ref", 4);
    if (ref && Z_TYPE_P(ref) == IS_STRING) {
        zend_string_release(current_base);
        return; /* Draft4-7: sibling keywords, including id/$id, do not apply */
    }

    zval *id = schema_find_id(ctx, schema);
    if (id && Z_TYPE_P(id) == IS_STRING && Z_STRLEN_P(id) > 0) {
        zend_string *resolved = uri_resolve(current_base, Z_STR_P(id));
        zend_string *resolved_doc = uri_without_fragment(resolved);

        registry_set_schema_base(ctx, schema, resolved_doc);
        registry_set_uri(ctx, resolved, schema);

        zend_string *fragment = uri_fragment(resolved);
        if (!fragment || ZSTR_LEN(fragment) == 0) {
            registry_set_uri(ctx, resolved_doc, schema);
        }
        if (fragment) {
            zend_string_release(fragment);
        }

        zend_string_release(current_base);
        current_base = resolved_doc;
        zend_string_release(resolved);
    }

    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "definitions", 11), current_base, depth);
    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "$defs", 5), current_base, depth);
    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "properties", 10), current_base, depth);
    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "patternProperties", 17), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "additionalProperties", 20), current_base, depth);
    json_schema_context_index_schema_array_or_schema(ctx, zend_hash_str_find(ht, "items", 5), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "additionalItems", 15), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "contains", 8), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "propertyNames", 13), current_base, depth);
    json_schema_context_index_dependencies(ctx, zend_hash_str_find(ht, "dependencies", 12), current_base, depth);
    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "allOf", 5), current_base, depth);
    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "anyOf", 5), current_base, depth);
    json_schema_context_index_schema_map_values(ctx, zend_hash_str_find(ht, "oneOf", 5), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "not", 3), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "if", 2), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "then", 4), current_base, depth);
    json_schema_context_index_schema_child(ctx, zend_hash_str_find(ht, "else", 4), current_base, depth);

    zend_string_release(current_base);
}

static void resolved_schema_dtor(zval *zv)
{
    zval *schema = Z_PTR_P(zv);
    zval_ptr_dtor(schema);
    efree(schema);
}

/* Each document lives in its own allocation because the registry keeps pointers to it, which a rehash would invalidate */
static zval *store_resolved_schema(json_schema_context *ctx, zend_string *doc_uri, zval *schema)
{
    zval *stored = emalloc(sizeof(zval));
    ZVAL_COPY_VALUE(stored, schema);
    zend_hash_update_ptr(ctx->resolved_schemas, doc_uri, stored);
    return stored;
}

static zval *json_schema_resolver_fetch(json_schema_context *ctx, zend_string *doc_uri, zend_string *source_base, zend_string *raw_ref)
{
    if (Z_TYPE(ctx->ref_resolver) == IS_UNDEF) {
        return NULL;
    }

    if (!ctx->resolved_schemas) {
        ALLOC_HASHTABLE(ctx->resolved_schemas);
        zend_hash_init(ctx->resolved_schemas, 8, NULL, resolved_schema_dtor, 0);
    }

    zval *cached = zend_hash_find_ptr(ctx->resolved_schemas, doc_uri);
    if (cached) {
        return cached;
    }
    if (ctx->unresolved_schemas && zend_hash_exists(ctx->unresolved_schemas, doc_uri)) {
        return NULL;
    }

    zval retval;
    zval params[3];
    ZVAL_UNDEF(&retval);
    ZVAL_STR_COPY(&params[0], doc_uri);
    if (source_base) {
        ZVAL_STR_COPY(&params[1], source_base);
    } else {
        ZVAL_EMPTY_STRING(&params[1]);
    }
    ZVAL_STR_COPY(&params[2], raw_ref);

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    zval *external_schema = NULL;

    if (zend_fcall_info_init(&ctx->ref_resolver, 0, &fci, &fcc, NULL, NULL) == SUCCESS) {
        fci.param_count = 3;
        fci.params = params;
        fci.retval = &retval;

        if (zend_call_function(&fci, &fcc) == SUCCESS && !EG(exception)) {
            zval *result = &retval;
            ZVAL_DEREF(result);
            zval normalized;
            if ((Z_TYPE_P(result) == IS_ARRAY || is_std_object(result))
                && schema_to_array(&normalized, result, 0) == SUCCESS) {
                external_schema = store_resolved_schema(ctx, doc_uri, &normalized);
                json_schema_context_index_schema(ctx, external_schema, doc_uri, 1, 0);
                if (!Z_ISUNDEF(retval)) {
                    zval_ptr_dtor(&retval);
                    ZVAL_UNDEF(&retval);
                }
            } else if (Z_TYPE_P(result) == IS_TRUE || Z_TYPE_P(result) == IS_FALSE) {
                zval bool_copy = *result;
                external_schema = store_resolved_schema(ctx, doc_uri, &bool_copy);
                json_schema_context_index_schema(ctx, external_schema, doc_uri, 1, 0);
                if (!Z_ISUNDEF(retval)) {
                    zval_ptr_dtor(&retval);
                    ZVAL_UNDEF(&retval);
                }
            } else if (!Z_ISUNDEF(retval)) {
                zval_ptr_dtor(&retval);
                ZVAL_UNDEF(&retval);
            }
        } else if (!Z_ISUNDEF(retval)) {
            zval_ptr_dtor(&retval);
            ZVAL_UNDEF(&retval);
        }
    }

    zval_ptr_dtor(&params[0]);
    zval_ptr_dtor(&params[1]);
    zval_ptr_dtor(&params[2]);

    if (!external_schema && !EG(exception)) {
        if (!ctx->unresolved_schemas) {
            ALLOC_HASHTABLE(ctx->unresolved_schemas);
            zend_hash_init(ctx->unresolved_schemas, 8, NULL, NULL, 0);
        }
        zend_hash_add_empty_element(ctx->unresolved_schemas, doc_uri);
    }

    return external_schema;
}

static zval *json_schema_resolve_full_uri(zend_string *full_uri, zend_string *source_base, zend_string *raw_ref, json_schema_context *ctx)
{
    zend_string *doc_uri = uri_without_fragment(full_uri);
    zend_string *fragment = uri_fragment(full_uri);

    zval *doc_schema = registry_get_uri(ctx, doc_uri);
    if (!doc_schema && ZSTR_LEN(doc_uri) == 0) {
        doc_schema = ctx->root_schema;
    }

    if (!doc_schema && Z_TYPE(ctx->ref_resolver) != IS_UNDEF) {
        doc_schema = json_schema_resolver_fetch(ctx, doc_uri, source_base, raw_ref);
    }

    if (!doc_schema) {
        if (fragment) {
            zend_string_release(fragment);
        }
        zend_string_release(doc_uri);
        return NULL;
    }

    if (!fragment || ZSTR_LEN(fragment) == 0) {
        if (fragment) {
            zend_string_release(fragment);
        }
        zend_string_release(doc_uri);
        return doc_schema;
    }

    zval *resolved = NULL;
    if (ZSTR_VAL(fragment)[0] == '/') {
        resolved = resolve_json_pointer(doc_schema, ZSTR_VAL(fragment));
        if (resolved && !registry_has_schema_base(ctx, resolved)) {
            /* Ensure base URIs are registered for subschemas reached through custom containers (e.g. OpenAPI components). */
            zend_string *doc_base = registry_get_schema_base(ctx, doc_schema);
            json_schema_context_index_schema(ctx, resolved, doc_base ? doc_base : doc_uri, 0, 0);
        }
    } else {
        resolved = registry_get_uri(ctx, full_uri);
    }

    zend_string_release(fragment);
    zend_string_release(doc_uri);
    return resolved;
}

zval *json_schema_resolve_ref(zend_string *ref, zval *ref_schema, json_schema_context *ctx)
{
    if (!ctx->root_schema) {
        return NULL;
    }

    zend_string *base = registry_get_schema_base(ctx, ref_schema);
    zend_string *empty = NULL;
    if (!base) {
        empty = json_schema_empty_string();
        base = empty;
    }

    zend_string *full_uri = uri_resolve(base, ref);
    zval *resolved = json_schema_resolve_full_uri(full_uri, base, ref, ctx);

    zend_string_release(full_uri);
    if (empty) {
        zend_string_release(empty);
    }
    return resolved;
}

int json_schema_validate_ref(zval *data, zend_string *ref, zval *ref_schema, json_schema_context *ctx)
{
    zval *resolved = json_schema_resolve_ref(ref, ref_schema, ctx);
    if (!resolved) {
        char msg[512];
        snprintf(msg, sizeof(msg), "Cannot resolve $ref '%s'", ZSTR_VAL(ref));
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_REF, msg, NULL);
        return 0;
    }

    return validate_against_schema(data, resolved, ctx);
}

/* ============================================================================
 * Type Validation
 * ========================================================================== */

int json_schema_validate_type(zval *data, zval *schema, json_schema_context *ctx)
{
    zval *type = NULL;

    if (Z_TYPE_P(schema) == IS_ARRAY) {
        type = zend_hash_str_find(Z_ARRVAL_P(schema), "type", 4);
    }

    if (!type) {
        return 1; /* No type constraint */
    }

    /* Handle array of types */
    if (Z_TYPE_P(type) == IS_ARRAY) {
        zval *type_val;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(type), type_val) {
            if (Z_TYPE_P(type_val) == IS_STRING) {
                if (json_schema_is_type(data, Z_STRVAL_P(type_val))) {
                    return 1;
                }
            }
        } ZEND_HASH_FOREACH_END();

        zend_string *actual_type = json_schema_get_type_name(data);
        char msg[256];
        snprintf(msg, sizeof(msg), "Type '%s' is not allowed", ZSTR_VAL(actual_type));
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH, msg, NULL);
        zend_string_release(actual_type);
        return 0;
    }

    /* Single type */
    if (Z_TYPE_P(type) == IS_STRING) {
        if (!json_schema_is_type(data, Z_STRVAL_P(type))) {
            zend_string *actual_type = json_schema_get_type_name(data);
            char msg[256];
            snprintf(msg, sizeof(msg), "Expected type '%s' but got '%s'",
                Z_STRVAL_P(type), ZSTR_VAL(actual_type));
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH, msg, NULL);
            zend_string_release(actual_type);
            return 0;
        }
    }

    return 1;
}

/* ============================================================================
 * Main Validation Logic
 * ========================================================================== */

static int validate_against_schema(zval *data, zval *schema, json_schema_context *ctx)
{
    if (UNEXPECTED(EG(exception))) {
        return 0;
    }
    ZVAL_DEREF(data);
    ZVAL_DEREF(schema);

    /* Check recursion depth limit */
    if (ctx->depth >= ctx->max_depth) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH,
            "Maximum validation depth exceeded (possible circular reference)", NULL);
        return keep_fatal_error(ctx);
    }
    ctx->depth++;

    /* Handle boolean schemas (Draft-06+) */
    if (Z_TYPE_P(schema) == IS_TRUE) {
        ctx->depth--;
        return 1;
    }
    if (Z_TYPE_P(schema) == IS_FALSE) {
        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH,
            "Schema is false, validation always fails", NULL);
        ctx->depth--;
        return 0;
    }

    if (Z_TYPE_P(schema) != IS_ARRAY) {
        invalid_schema_error(schema, ctx);
        ctx->depth--;
        return 0;
    }

    HashTable *schema_ht = Z_ARRVAL_P(schema);
    int valid = 1;
    zval *val;

    /* $ref - if present, should be processed first */
    val = zend_hash_str_find(schema_ht, "$ref", 4);
    if (val && Z_TYPE_P(val) == IS_STRING) {
        if (!json_schema_validate_ref(data, Z_STR_P(val), schema, ctx)) {
            valid = 0;
        }
        ctx->depth--;
        return valid; /* Draft4-7: sibling keywords are ignored */
    }

    /* Coerce a temporary value rather than mutating the caller's data (COW/OPcache safe). */
    zval coerced;
    if ((ctx->check_mode & JSON_SCHEMA_CHECK_MODE_COERCE_TYPES) && Z_TYPE_P(data) == IS_STRING) {
        zval *type_val = zend_hash_str_find(schema_ht, "type", 4);
        if (type_val) {
            ZVAL_DEREF(type_val);
            if (Z_TYPE_P(type_val) == IS_STRING &&
                json_schema_coerce_type(data, Z_STRVAL_P(type_val), &coerced)) {
                data = &coerced;
            } else if (Z_TYPE_P(type_val) == IS_ARRAY) {
                int already_matches = 0;
                zval *t;
                ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(type_val), t) {
                    if (Z_TYPE_P(t) == IS_STRING && json_schema_is_type(data, Z_STRVAL_P(t))) {
                        already_matches = 1;
                        break;
                    }
                } ZEND_HASH_FOREACH_END();
                if (!already_matches) {
                    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(type_val), t) {
                        if (Z_TYPE_P(t) == IS_STRING && json_schema_coerce_type(data, Z_STRVAL_P(t), &coerced)) {
                            data = &coerced;
                            break;
                        }
                    } ZEND_HASH_FOREACH_END();
                }
            }
        }
    }

    /* Type validation */
    if (!json_schema_validate_type(data, schema, ctx)) {
        valid = 0;
    }

    /* Enum validation */
    val = zend_hash_str_find(schema_ht, "enum", 4);
    if (val) {
        if (!json_schema_validate_enum(data, val, ctx)) {
            valid = 0;
        }
    }

    /* Const validation (Draft-06+) */
    val = zend_hash_str_find(schema_ht, "const", 5);
    if (val) {
        if (!json_schema_validate_const(data, val, ctx)) {
            valid = 0;
        }
    }

    /* String constraints */
    if (Z_TYPE_P(data) == IS_STRING) {
        val = zend_hash_str_find(schema_ht, "minLength", 9);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_min_length(data, zval_get_long(val), ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "maxLength", 9);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_max_length(data, zval_get_long(val), ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "pattern", 7);
        if (val && Z_TYPE_P(val) == IS_STRING) {
            if (!json_schema_validate_pattern(data, Z_STR_P(val), ctx)) {
                valid = 0;
            }
        }

        /* Format validation */
        if (!(ctx->check_mode & JSON_SCHEMA_CHECK_MODE_DISABLE_FORMAT)) {
            val = zend_hash_str_find(schema_ht, "format", 6);
            if (val && Z_TYPE_P(val) == IS_STRING) {
                if (!json_schema_validate_format(data, Z_STR_P(val), ctx)) {
                    valid = 0;
                }
            }
        }
    }

    /* Number constraints */
    if (Z_TYPE_P(data) == IS_LONG || Z_TYPE_P(data) == IS_DOUBLE) {
        val = zend_hash_str_find(schema_ht, "minimum", 7);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            zval *exclusive = zend_hash_str_find(schema_ht, "exclusiveMinimum", 16);
            zend_bool is_exclusive = exclusive && Z_TYPE_P(exclusive) == IS_TRUE;
            if (!json_schema_validate_minimum(data, val, is_exclusive, ctx)) {
                valid = 0;
            }
        }

        /* Draft-06+ exclusiveMinimum as number */
        val = zend_hash_str_find(schema_ht, "exclusiveMinimum", 16);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_minimum(data, val, 1, ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "maximum", 7);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            zval *exclusive = zend_hash_str_find(schema_ht, "exclusiveMaximum", 16);
            zend_bool is_exclusive = exclusive && Z_TYPE_P(exclusive) == IS_TRUE;
            if (!json_schema_validate_maximum(data, val, is_exclusive, ctx)) {
                valid = 0;
            }
        }

        /* Draft-06+ exclusiveMaximum as number */
        val = zend_hash_str_find(schema_ht, "exclusiveMaximum", 16);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_maximum(data, val, 1, ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "multipleOf", 10);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_multiple_of(data, val, ctx)) {
                valid = 0;
            }
        }
    }

    /* Array constraints */
    if (json_schema_is_type(data, "array")) {
        val = zend_hash_str_find(schema_ht, "minItems", 8);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_min_items(data, zval_get_long(val), ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "maxItems", 8);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_max_items(data, zval_get_long(val), ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "uniqueItems", 11);
        if (val && (Z_TYPE_P(val) == IS_TRUE)) {
            if (!json_schema_validate_unique_items(data, ctx)) {
                valid = 0;
            }
        }

        /* Items validation */
        val = zend_hash_str_find(schema_ht, "items", 5);
        zval *additional_items = zend_hash_str_find(schema_ht, "additionalItems", 15);

        if (val) {
            zval *item;
            zend_ulong idx = 0;

            if (Z_TYPE_P(val) == IS_ARRAY) {
                /* A list of schemas is tuple validation; an object is a single schema.
                 * PHP arrays cannot distinguish {} from [] in array-decoded schemas, so keep the legacy
                 * single-schema behavior for empty arrays unless the source schema was an object. */
                if (!is_schema_object_array(val) && zend_array_is_list(Z_ARRVAL_P(val)) &&
                    (zend_hash_num_elements(Z_ARRVAL_P(val)) > 0 || is_schema_object_array(schema))) {
                    /* Tuple validation - items is an array of schemas */
                    zend_ulong items_count = zend_hash_num_elements(Z_ARRVAL_P(val));

                    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(data), item) {
                        if (idx < items_count) {
                            /* Validate against items schema */
                            zval *item_schema = zend_hash_index_find(Z_ARRVAL_P(val), idx);
                            if (item_schema) {
                                json_schema_context_push_path_index(ctx, idx);
                                if (!validate_against_schema(item, item_schema, ctx)) {
                                    valid = 0;
                                }
                                json_schema_context_pop_path(ctx);
                            }
                        } else {
                            /* Additional items - beyond the items array */
                            if (additional_items) {
                                if (Z_TYPE_P(additional_items) == IS_FALSE) {
                                    char msg[256];
                                    snprintf(msg, sizeof(msg), "Additional item at index %llu is not allowed",
                                        (unsigned long long)idx);
                                    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ADDITIONAL_PROPERTIES, msg, NULL);
                                    valid = 0;
                                } else if (Z_TYPE_P(additional_items) == IS_ARRAY) {
                                    json_schema_context_push_path_index(ctx, idx);
                                    if (!validate_against_schema(item, additional_items, ctx)) {
                                        valid = 0;
                                    }
                                    json_schema_context_pop_path(ctx);
                                } else if (Z_TYPE_P(additional_items) != IS_TRUE) {
                                    valid = invalid_schema_error(additional_items, ctx);
                                }
                                /* true or not present = allow any additional items */
                            }
                        }
                        idx++;
                    } ZEND_HASH_FOREACH_END();
                } else {
                    /* Single schema for all items */
                    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(data), item) {
                        json_schema_context_push_path_index(ctx, idx);
                        if (!validate_against_schema(item, val, ctx)) {
                            valid = 0;
                        }
                        json_schema_context_pop_path(ctx);
                        idx++;
                    } ZEND_HASH_FOREACH_END();
                }
            } else if (Z_TYPE_P(val) == IS_FALSE) {
                /* items: false - no items allowed */
                if (zend_hash_num_elements(Z_ARRVAL_P(data)) > 0) {
                    json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH,
                        "Array items are not allowed", NULL);
                    valid = 0;
                }
            } else if (Z_TYPE_P(val) != IS_TRUE) {
                valid = invalid_schema_error(val, ctx);
            }
            /* items: true - all items allowed (default) */
        }

        /* Contains validation (Draft-06+) */
        val = zend_hash_str_find(schema_ht, "contains", 8);
        if (val) {
            if (!json_schema_validate_contains(data, val, ctx)) {
                valid = 0;
            }
        }
    }

    /* Object constraints */
    if (json_schema_is_type(data, "object")) {
        val = zend_hash_str_find(schema_ht, "minProperties", 13);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_min_properties(data, zval_get_long(val), ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "maxProperties", 13);
        if (val && (Z_TYPE_P(val) == IS_LONG || Z_TYPE_P(val) == IS_DOUBLE)) {
            if (!json_schema_validate_max_properties(data, zval_get_long(val), ctx)) {
                valid = 0;
            }
        }

        val = zend_hash_str_find(schema_ht, "required", 8);
        if (val) {
            if (!json_schema_validate_required(data, val, ctx)) {
                valid = 0;
            }
        }

        /* Properties validation */
        zval *properties = zend_hash_str_find(schema_ht, "properties", 10);
        zval *pattern_properties = zend_hash_str_find(schema_ht, "patternProperties", 17);
        zval *additional_properties = zend_hash_str_find(schema_ht, "additionalProperties", 20);

        if (properties && Z_TYPE_P(properties) != IS_ARRAY) {
            valid = invalid_schema_error(properties, ctx);
        }
        if (pattern_properties && Z_TYPE_P(pattern_properties) != IS_ARRAY) {
            valid = invalid_schema_error(pattern_properties, ctx);
        }

        /* Run if any of properties, patternProperties, or additionalProperties are present */
        if ((properties && Z_TYPE_P(properties) == IS_ARRAY) ||
            (pattern_properties && Z_TYPE_P(pattern_properties) == IS_ARRAY) ||
            additional_properties) {

            HashTable *data_ht = (Z_TYPE_P(data) == IS_ARRAY) ? Z_ARRVAL_P(data) : get_object_properties_ht(data);
            if (!data_ht) {
                goto properties_done;
            }
            zend_string *raw_key;
            zend_ulong idx;
            zval *prop_val;

            ZEND_HASH_FOREACH_KEY_VAL_IND(data_ht, idx, raw_key, prop_val) {
                if (Z_TYPE_P(prop_val) == IS_UNDEF || is_mangled_non_public_key(data, raw_key)) {
                    continue;
                }
                zend_string *key = property_name(raw_key, idx);
                int matched = 0;

                /* Check properties */
                if (properties && Z_TYPE_P(properties) == IS_ARRAY) {
                    zval *prop_schema = zend_symtable_find(Z_ARRVAL_P(properties), key);
                    if (prop_schema) {
                        json_schema_context_push_path(ctx, ZSTR_VAL(key));
                        if (!validate_against_schema(prop_val, prop_schema, ctx)) {
                            valid = 0;
                        }
                        json_schema_context_pop_path(ctx);
                        matched = 1;
                    }
                }

                /* Pattern properties */
                if (pattern_properties && Z_TYPE_P(pattern_properties) == IS_ARRAY) {
                    zend_string *raw_pattern;
                    zend_ulong pattern_idx;
                    zval *pattern_schema;

                    ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(pattern_properties), pattern_idx, raw_pattern, pattern_schema) {
                        if (is_schema_marker_key(raw_pattern)) {
                            continue;
                        }
                        zend_string *pattern = property_name(raw_pattern, pattern_idx);
                        zend_string *regex_str = json_schema_build_pcre_pattern(pattern);
                        zend_string_release(pattern);
                        pcre_cache_entry *pce = regex_str ? json_schema_compile_pattern(regex_str) : NULL;
                        if (regex_str) {
                            zend_string_release(regex_str);
                        }

                        if (!pce) {
                            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_PATTERN_MISMATCH,
                                "Invalid regular expression pattern", NULL);
                            valid = keep_fatal_error(ctx);
                        } else {
                            zval matches, retval;
                            ZVAL_UNDEF(&matches);
                            ZVAL_UNDEF(&retval);

#if PHP_VERSION_ID >= 80400
                            php_pcre_match_impl(pce, key, &retval, &matches, 0, 0, 0);
#else
                            php_pcre_match_impl(pce, key, &retval, &matches, 0, 0, 0, 0);
#endif

                            if (Z_TYPE(retval) != IS_LONG) {
                                json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_PATTERN_MISMATCH,
                                    "Regular expression evaluation failed", ZSTR_VAL(key));
                                valid = 0;
                            } else if (Z_LVAL(retval) > 0) {
                                json_schema_context_push_path(ctx, ZSTR_VAL(key));
                                if (!validate_against_schema(prop_val, pattern_schema, ctx)) {
                                    valid = 0;
                                }
                                json_schema_context_pop_path(ctx);
                                matched = 1;
                            }

                            zval_ptr_dtor(&matches);
                            if (!Z_ISUNDEF(retval)) {
                                zval_ptr_dtor(&retval);
                            }
                        }
                    } ZEND_HASH_FOREACH_END();
                }

                /* Additional properties */
                if (!matched && additional_properties) {
                    if (Z_TYPE_P(additional_properties) == IS_FALSE) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "Additional property '%s' is not allowed", ZSTR_VAL(key));
                        json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_ADDITIONAL_PROPERTIES, msg, ZSTR_VAL(key));
                        valid = 0;
                    } else if (Z_TYPE_P(additional_properties) == IS_ARRAY) {
                        json_schema_context_push_path(ctx, ZSTR_VAL(key));
                        if (!validate_against_schema(prop_val, additional_properties, ctx)) {
                            valid = 0;
                        }
                        json_schema_context_pop_path(ctx);
                    } else if (Z_TYPE_P(additional_properties) != IS_TRUE) {
                        valid = invalid_schema_error(additional_properties, ctx);
                    }
                }
                zend_string_release(key);
            } ZEND_HASH_FOREACH_END();
            properties_done: ;
        }

        /* Property names validation (Draft-06+) */
        val = zend_hash_str_find(schema_ht, "propertyNames", 13);
        if (val) {
            if (!json_schema_validate_property_names(data, val, ctx)) {
                valid = 0;
            }
        }

        /* Dependencies validation */
        val = zend_hash_str_find(schema_ht, "dependencies", 12);
        if (val) {
            if (!json_schema_validate_dependencies(data, val, ctx)) {
                valid = 0;
            }
        }
    }

    /* Combinators */
    val = zend_hash_str_find(schema_ht, "allOf", 5);
    if (val) {
        if (!json_schema_validate_all_of(data, val, ctx)) {
            valid = 0;
        }
    }

    val = zend_hash_str_find(schema_ht, "anyOf", 5);
    if (val) {
        if (!json_schema_validate_any_of(data, val, ctx)) {
            valid = 0;
        }
    }

    val = zend_hash_str_find(schema_ht, "oneOf", 5);
    if (val) {
        if (!json_schema_validate_one_of(data, val, ctx)) {
            valid = 0;
        }
    }

    val = zend_hash_str_find(schema_ht, "not", 3);
    if (val) {
        if (!json_schema_validate_not(data, val, ctx)) {
            valid = 0;
        }
    }

    /* Conditional validation (Draft-07+) */
    zval *if_schema = zend_hash_str_find(schema_ht, "if", 2);
    if (if_schema) {
        zval *then_schema = zend_hash_str_find(schema_ht, "then", 4);
        zval *else_schema = zend_hash_str_find(schema_ht, "else", 4);
        if (!json_schema_validate_if_then_else(data, if_schema, then_schema, else_schema, ctx)) {
            valid = 0;
        }
    }

    ctx->depth--;
    return valid;
}

int json_schema_validate(zval *data, zval *schema, json_schema_context *ctx)
{
    ZVAL_DEREF(schema);
    if (Z_TYPE_P(schema) == IS_ARRAY || is_std_object(schema)) {
        if (schema_to_array(&ctx->schema_copy, schema, 0) == FAILURE) {
            json_schema_context_add_error(ctx, JSON_SCHEMA_ERROR_TYPE_MISMATCH,
                "Maximum validation depth exceeded (possible circular reference)", NULL);
            return 0;
        }
        schema = &ctx->schema_copy;
    }

    /* Store root schema for $ref resolution */
    ctx->root_schema = schema;

    detect_draft_from_schema(ctx, schema);

    zend_string *root_base = ctx->base_uri ? zend_string_copy(ctx->base_uri) : json_schema_empty_string();
    json_schema_context_index_schema(ctx, schema, root_base, 1, 0);
    zend_string_release(root_base);

    return report_fatal_error(ctx, validate_against_schema(data, schema, ctx));
}
