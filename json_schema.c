/*
 * JSON Schema Validator for PHP
 *
 * A PHP extension that provides JSON Schema validation functionality.
 * Based on the API design of jsonrainbow/json-schema.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#include "ext/standard/info.h"
#include "ext/json/php_json.h"
#include "zend_exceptions.h"
#include "zend_interfaces.h"
#include "zend_smart_str.h"
#include "php_json_schema.h"
#include "validator.h"

/* Class entries */
zend_class_entry *json_schema_validator_ce;
zend_class_entry *json_schema_constraint_ce;
zend_class_entry *json_schema_exception_ce;

/* Object handlers */
static zend_object_handlers json_schema_validator_handlers;

/* Validator object structure */
typedef struct _json_schema_validator_object {
    int check_mode;
    zval errors;        /* Array of error objects */
    zval ref_resolver;  /* PHP callback for external $ref resolution */
    zend_string *base_uri; /* Base URI for relative $ref resolution */
    zend_object std;
} json_schema_validator_object;

static inline json_schema_validator_object *json_schema_validator_from_obj(zend_object *obj) {
    return (json_schema_validator_object *)((char *)(obj) - offsetof(json_schema_validator_object, std));
}

#define Z_JSON_SCHEMA_VALIDATOR_P(zv) json_schema_validator_from_obj(Z_OBJ_P(zv))

/* ============================================================================
 * Validator Class Methods
 * ========================================================================== */

static zend_object *json_schema_validator_create_object(zend_class_entry *ce)
{
    json_schema_validator_object *intern = zend_object_alloc(sizeof(json_schema_validator_object), ce);

    intern->check_mode = JSON_SCHEMA_CHECK_MODE_NORMAL;
    array_init(&intern->errors);
    ZVAL_UNDEF(&intern->ref_resolver);
    intern->base_uri = NULL;

    zend_object_std_init(&intern->std, ce);
    object_properties_init(&intern->std, ce);

    intern->std.handlers = &json_schema_validator_handlers;

    return &intern->std;
}

static void json_schema_validator_free_object(zend_object *obj)
{
    json_schema_validator_object *intern = json_schema_validator_from_obj(obj);

    zval_ptr_dtor(&intern->errors);
    if (Z_TYPE(intern->ref_resolver) != IS_UNDEF) {
        zval_ptr_dtor(&intern->ref_resolver);
    }
    if (intern->base_uri) {
        zend_string_release(intern->base_uri);
    }
    zend_object_std_dtor(&intern->std);
}

static HashTable *json_schema_validator_get_gc(zend_object *obj, zval **table, int *n)
{
    json_schema_validator_object *intern = json_schema_validator_from_obj(obj);
    zend_get_gc_buffer *gc_buffer = zend_get_gc_buffer_create();

    zend_get_gc_buffer_add_zval(gc_buffer, &intern->errors);
    if (Z_TYPE(intern->ref_resolver) != IS_UNDEF) {
        zend_get_gc_buffer_add_zval(gc_buffer, &intern->ref_resolver);
    }
    zend_get_gc_buffer_use(gc_buffer, table, n);

    if (obj->properties || obj->ce->default_properties_count > 0) {
        return zend_std_get_properties(obj);
    }

    return NULL;
}

static zend_object *json_schema_validator_clone_obj(zend_object *old_obj)
{
    json_schema_validator_object *old_intern = json_schema_validator_from_obj(old_obj);
    zend_object *new_obj = json_schema_validator_create_object(old_obj->ce);
    json_schema_validator_object *new_intern = json_schema_validator_from_obj(new_obj);

    new_intern->check_mode = old_intern->check_mode;

    zval_ptr_dtor(&new_intern->errors);
    ZVAL_COPY(&new_intern->errors, &old_intern->errors);

    if (Z_TYPE(old_intern->ref_resolver) != IS_UNDEF) {
        ZVAL_COPY(&new_intern->ref_resolver, &old_intern->ref_resolver);
    }
    if (old_intern->base_uri) {
        new_intern->base_uri = zend_string_copy(old_intern->base_uri);
    }

    zend_objects_clone_members(new_obj, old_obj);

    return new_obj;
}

/* Map error code to constraint name string (jsonrainbow compatible) */
static const char *get_constraint_name(int constraint)
{
    switch (constraint) {
        case JSON_SCHEMA_ERROR_TYPE_MISMATCH: return "type";
        case JSON_SCHEMA_ERROR_MIN_LENGTH: return "minLength";
        case JSON_SCHEMA_ERROR_MAX_LENGTH: return "maxLength";
        case JSON_SCHEMA_ERROR_PATTERN_MISMATCH: return "pattern";
        case JSON_SCHEMA_ERROR_MINIMUM: return "minimum";
        case JSON_SCHEMA_ERROR_MAXIMUM: return "maximum";
        case JSON_SCHEMA_ERROR_EXCLUSIVE_MINIMUM: return "exclusiveMinimum";
        case JSON_SCHEMA_ERROR_EXCLUSIVE_MAXIMUM: return "exclusiveMaximum";
        case JSON_SCHEMA_ERROR_MULTIPLE_OF: return "multipleOf";
        case JSON_SCHEMA_ERROR_MIN_ITEMS: return "minItems";
        case JSON_SCHEMA_ERROR_MAX_ITEMS: return "maxItems";
        case JSON_SCHEMA_ERROR_UNIQUE_ITEMS: return "uniqueItems";
        case JSON_SCHEMA_ERROR_CONTAINS: return "contains";
        case JSON_SCHEMA_ERROR_MIN_PROPERTIES: return "minProperties";
        case JSON_SCHEMA_ERROR_MAX_PROPERTIES: return "maxProperties";
        case JSON_SCHEMA_ERROR_REQUIRED_PROPERTY: return "required";
        case JSON_SCHEMA_ERROR_ADDITIONAL_PROPERTIES: return "additionalProperties";
        case JSON_SCHEMA_ERROR_PROPERTY_NAMES: return "propertyNames";
        case JSON_SCHEMA_ERROR_ENUM_MISMATCH: return "enum";
        case JSON_SCHEMA_ERROR_CONST_MISMATCH: return "const";
        case JSON_SCHEMA_ERROR_FORMAT: return "format";
        case JSON_SCHEMA_ERROR_ALL_OF: return "allOf";
        case JSON_SCHEMA_ERROR_ANY_OF: return "anyOf";
        case JSON_SCHEMA_ERROR_ONE_OF: return "oneOf";
        case JSON_SCHEMA_ERROR_NOT: return "not";
        case JSON_SCHEMA_ERROR_IF_THEN_ELSE: return "if";
        case JSON_SCHEMA_ERROR_REF: return "$ref";
        default: return "unknown";
    }
}

/* Convert pointer path to property path (jsonrainbow compatible) */
static zend_string *pointer_to_property(zend_string *pointer)
{
    if (!pointer || ZSTR_LEN(pointer) == 0) {
        return zend_string_init("", 0, 0);
    }

    /* Convert /foo/bar to foo.bar */
    smart_str result = {0};
    const char *p = ZSTR_VAL(pointer);

    /* Skip leading slash */
    if (*p == '/') p++;

    while (*p) {
        if (*p == '/') {
            smart_str_appendc(&result, '.');
        } else {
            smart_str_appendc(&result, *p);
        }
        p++;
    }

    smart_str_0(&result);
    return smart_str_extract(&result);
}

/* Convert validation errors to PHP array */
static void errors_to_array(json_schema_context *ctx, zval *errors_array)
{
    json_schema_error *error = ctx->errors;

    while (error) {
        zval error_obj;
        array_init(&error_obj);

        /* property: use pre-built property from validator, fallback to conversion */
        if (error->property) {
            add_assoc_str(&error_obj, "property", zend_string_copy(error->property));
        } else {
            zend_string *property = pointer_to_property(error->pointer);
            add_assoc_str(&error_obj, "property", property);
        }

        /* pointer: JSON pointer format (/foo/bar) */
        if (error->pointer) {
            add_assoc_str(&error_obj, "pointer", zend_string_copy(error->pointer));
        } else {
            add_assoc_string(&error_obj, "pointer", "");
        }

        /* message */
        add_assoc_str(&error_obj, "message", zend_string_copy(error->message));

        /* constraint: string name (jsonrainbow compatible) */
        add_assoc_string(&error_obj, "constraint", get_constraint_name(error->constraint));

        /* context: ERROR_DOCUMENT_VALIDATION = 1 */
        add_assoc_long(&error_obj, "context", 1);

        add_next_index_zval(errors_array, &error_obj);
        error = error->next;
    }
}

static void apply_context_options(json_schema_context *ctx, zval *options)
{
    if (!options) {
        return;
    }
    ZVAL_DEREF(options);
    if (Z_TYPE_P(options) != IS_ARRAY) {
        return;
    }

    zval *resolver = zend_hash_str_find(Z_ARRVAL_P(options), "resolver", sizeof("resolver") - 1);
    if (resolver) {
        ZVAL_DEREF(resolver);
        if (Z_TYPE_P(resolver) != IS_NULL && !zend_is_callable(resolver, 0, NULL)) {
            zend_throw_exception(zend_ce_type_error, "options['resolver'] must be callable or null", 0);
            return;
        }
        json_schema_context_set_resolver(ctx, resolver);
    }

    zval *base_uri = zend_hash_str_find(Z_ARRVAL_P(options), "baseUri", sizeof("baseUri") - 1);
    if (base_uri) {
        ZVAL_DEREF(base_uri);
        if (Z_TYPE_P(base_uri) == IS_NULL) {
            json_schema_context_set_base_uri(ctx, NULL);
        } else if (Z_TYPE_P(base_uri) == IS_STRING) {
            json_schema_context_set_base_uri(ctx, Z_STR_P(base_uri));
        } else {
            zend_throw_exception(zend_ce_type_error, "options['baseUri'] must be string or null", 0);
            return;
        }
    }

    zval *draft = zend_hash_str_find(Z_ARRVAL_P(options), "draft", sizeof("draft") - 1);
    if (draft) {
        ZVAL_DEREF(draft);
        if (Z_TYPE_P(draft) == IS_NULL) {
            json_schema_context_set_draft(ctx, NULL);
        } else if (Z_TYPE_P(draft) == IS_STRING) {
            if (!json_schema_context_set_draft(ctx, Z_STR_P(draft))) {
                zend_throw_exception(zend_ce_value_error,
                    "options['draft'] must be one of draft4, draft6, draft7 (or 4, 6, 7)", 0);
                return;
            }
        } else {
            zend_throw_exception(zend_ce_type_error, "options['draft'] must be string or null", 0);
            return;
        }
    }
}

/* {{{ proto void JsonSchema\Ext\Validator::__construct(int $checkMode = Constraint::CHECK_MODE_NORMAL) */
PHP_METHOD(JsonSchema_Validator, __construct)
{
    zend_long check_mode = JSON_SCHEMA_CHECK_MODE_NORMAL;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(check_mode)
    ZEND_PARSE_PARAMETERS_END();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);
    intern->check_mode = (int)check_mode;
}
/* }}} */

/* {{{ proto bool JsonSchema\Ext\Validator::validate(mixed $data, mixed $schema, ?int $checkMode = null, array $options = [])
   Validates data against a JSON Schema */
PHP_METHOD(JsonSchema_Validator, validate)
{
    zval *data;
    zval *schema;
    zend_long check_mode = 0;
    bool check_mode_is_null = true;
    zval *options = NULL;

    ZEND_PARSE_PARAMETERS_START(2, 4)
        Z_PARAM_ZVAL(data)
        Z_PARAM_ZVAL(schema)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG_OR_NULL(check_mode, check_mode_is_null)
        Z_PARAM_ZVAL(options)
    ZEND_PARSE_PARAMETERS_END();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    /* Use instance check_mode if not specified */
    if (check_mode_is_null) {
        check_mode = intern->check_mode;
    }

    if (options) {
        ZVAL_DEREF(options);
    }
    if (options && Z_TYPE_P(options) != IS_ARRAY) {
        zend_throw_exception(zend_ce_type_error, "options must be an array", 0);
        return;
    }

    /* Clear previous errors */
    zval_ptr_dtor(&intern->errors);
    array_init(&intern->errors);

    /* Create validation context */
    json_schema_context *ctx = json_schema_context_create((int)check_mode);

    /* Set external ref resolver if configured */
    if (Z_TYPE(intern->ref_resolver) != IS_UNDEF) {
        json_schema_context_set_resolver(ctx, &intern->ref_resolver);
    }
    if (intern->base_uri) {
        json_schema_context_set_base_uri(ctx, intern->base_uri);
    }
    apply_context_options(ctx, options);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }

    /* Perform validation */
    int result = json_schema_validate(data, schema, ctx);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }

    /* Replace errors after validation so re-entrant resolver calls do not pollute this result */
    zval_ptr_dtor(&intern->errors);
    array_init(&intern->errors);
    errors_to_array(ctx, &intern->errors);

    /* Check for exception mode */
    if (!result && (check_mode & JSON_SCHEMA_CHECK_MODE_EXCEPTIONS)) {
        json_schema_context_free(ctx);

        zend_throw_exception(json_schema_exception_ce,
            "JSON Schema validation failed", 0);
        RETURN_THROWS();
    }

    json_schema_context_free(ctx);

    RETURN_BOOL(result);
}
/* }}} */

/* {{{ proto bool JsonSchema\Ext\Validator::isValid()
   Returns whether the last validation was valid */
PHP_METHOD(JsonSchema_Validator, isValid)
{
    ZEND_PARSE_PARAMETERS_NONE();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    RETURN_BOOL(zend_hash_num_elements(Z_ARRVAL(intern->errors)) == 0);
}
/* }}} */

/* {{{ proto array JsonSchema\Ext\Validator::getErrors()
   Returns the validation errors from the last validation */
PHP_METHOD(JsonSchema_Validator, getErrors)
{
    ZEND_PARSE_PARAMETERS_NONE();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    RETURN_ZVAL(&intern->errors, 1, 0);
}
/* }}} */

/* {{{ proto void JsonSchema\Ext\Validator::reset()
   Resets the validator state */
PHP_METHOD(JsonSchema_Validator, reset)
{
    ZEND_PARSE_PARAMETERS_NONE();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    zval_ptr_dtor(&intern->errors);
    array_init(&intern->errors);
}
/* }}} */

/* {{{ proto int JsonSchema\Ext\Validator::getCheckMode()
   Returns the current check mode */
PHP_METHOD(JsonSchema_Validator, getCheckMode)
{
    ZEND_PARSE_PARAMETERS_NONE();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    RETURN_LONG(intern->check_mode);
}
/* }}} */

/* {{{ proto void JsonSchema\Ext\Validator::setCheckMode(int $checkMode)
   Sets the check mode */
PHP_METHOD(JsonSchema_Validator, setCheckMode)
{
    zend_long check_mode;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(check_mode)
    ZEND_PARSE_PARAMETERS_END();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);
    intern->check_mode = (int)check_mode;
}
/* }}} */

/* {{{ proto void JsonSchema\Ext\Validator::setRefResolver(?callable $resolver)
   Sets the external $ref resolver callback */
PHP_METHOD(JsonSchema_Validator, setRefResolver)
{
    zval *resolver = NULL;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ZVAL(resolver)
    ZEND_PARSE_PARAMETERS_END();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    /* Release old resolver if set */
    if (Z_TYPE(intern->ref_resolver) != IS_UNDEF) {
        zval_ptr_dtor(&intern->ref_resolver);
        ZVAL_UNDEF(&intern->ref_resolver);
    }

    /* Set new resolver if callable */
    if (resolver) {
        ZVAL_DEREF(resolver);
    }
    if (resolver && Z_TYPE_P(resolver) != IS_NULL) {
        if (!zend_is_callable(resolver, 0, NULL)) {
            zend_throw_exception(zend_ce_type_error, "Resolver must be callable or null", 0);
            return;
        }
        ZVAL_COPY(&intern->ref_resolver, resolver);
    }
}
/* }}} */

/* {{{ proto void JsonSchema\Ext\Validator::setBaseUri(?string $baseUri)
   Sets the base URI for relative $ref resolution */
PHP_METHOD(JsonSchema_Validator, setBaseUri)
{
    zend_string *base_uri = NULL;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR_OR_NULL(base_uri)
    ZEND_PARSE_PARAMETERS_END();

    json_schema_validator_object *intern = Z_JSON_SCHEMA_VALIDATOR_P(ZEND_THIS);

    /* Release old base_uri if set */
    if (intern->base_uri) {
        zend_string_release(intern->base_uri);
        intern->base_uri = NULL;
    }

    /* Set new base_uri */
    if (base_uri) {
        intern->base_uri = zend_string_copy(base_uri);
    }
}
/* }}} */

/* ============================================================================
 * Procedural API Functions
 * ========================================================================== */

/* {{{ proto bool json_schema_validate(mixed $data, mixed $schema, int $checkMode = 0)
   Validates data against a JSON Schema */
PHP_FUNCTION(json_schema_validate)
{
    zval *data;
    zval *schema;
    zval *options = NULL;
    zend_long check_mode = JSON_SCHEMA_CHECK_MODE_NORMAL;

    ZEND_PARSE_PARAMETERS_START(2, 4)
        Z_PARAM_ZVAL(data)
        Z_PARAM_ZVAL(schema)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(check_mode)
        Z_PARAM_ZVAL(options)
    ZEND_PARSE_PARAMETERS_END();

    if (options) {
        ZVAL_DEREF(options);
    }
    if (options && Z_TYPE_P(options) != IS_ARRAY) {
        zend_throw_exception(zend_ce_type_error, "options must be an array", 0);
        return;
    }

    json_schema_context *ctx = json_schema_context_create((int)check_mode);
    apply_context_options(ctx, options);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }
    int result = json_schema_validate(data, schema, ctx);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }
    if (!result && (check_mode & JSON_SCHEMA_CHECK_MODE_EXCEPTIONS)) {
        json_schema_context_free(ctx);
        zend_throw_exception(json_schema_exception_ce, "JSON Schema validation failed", 0);
        RETURN_THROWS();
    }
    json_schema_context_free(ctx);

    RETURN_BOOL(result);
}
/* }}} */

/* {{{ proto array json_schema_validate_with_errors(mixed $data, mixed $schema, int $checkMode = 0)
   Validates data against a JSON Schema and returns errors */
PHP_FUNCTION(json_schema_validate_with_errors)
{
    zval *data;
    zval *schema;
    zval *options = NULL;
    zend_long check_mode = JSON_SCHEMA_CHECK_MODE_NORMAL;

    ZEND_PARSE_PARAMETERS_START(2, 4)
        Z_PARAM_ZVAL(data)
        Z_PARAM_ZVAL(schema)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(check_mode)
        Z_PARAM_ZVAL(options)
    ZEND_PARSE_PARAMETERS_END();

    if (options) {
        ZVAL_DEREF(options);
    }
    if (options && Z_TYPE_P(options) != IS_ARRAY) {
        zend_throw_exception(zend_ce_type_error, "options must be an array", 0);
        return;
    }

    json_schema_context *ctx = json_schema_context_create((int)check_mode);
    apply_context_options(ctx, options);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }
    int result = json_schema_validate(data, schema, ctx);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }
    if (!result && (check_mode & JSON_SCHEMA_CHECK_MODE_EXCEPTIONS)) {
        json_schema_context_free(ctx);
        zend_throw_exception(json_schema_exception_ce, "JSON Schema validation failed", 0);
        RETURN_THROWS();
    }

    array_init(return_value);
    add_assoc_bool(return_value, "valid", result);

    zval errors;
    array_init(&errors);
    errors_to_array(ctx, &errors);
    add_assoc_zval(return_value, "errors", &errors);

    json_schema_context_free(ctx);
}
/* }}} */

/* {{{ proto array json_schema_get_errors(mixed $data, mixed $schema, int $checkMode = 0)
   Validates data against a JSON Schema and returns only the errors array */
PHP_FUNCTION(json_schema_get_errors)
{
    zval *data;
    zval *schema;
    zval *options = NULL;
    zend_long check_mode = JSON_SCHEMA_CHECK_MODE_NORMAL;

    ZEND_PARSE_PARAMETERS_START(2, 4)
        Z_PARAM_ZVAL(data)
        Z_PARAM_ZVAL(schema)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(check_mode)
        Z_PARAM_ZVAL(options)
    ZEND_PARSE_PARAMETERS_END();

    if (options) {
        ZVAL_DEREF(options);
    }
    if (options && Z_TYPE_P(options) != IS_ARRAY) {
        zend_throw_exception(zend_ce_type_error, "options must be an array", 0);
        return;
    }

    json_schema_context *ctx = json_schema_context_create((int)check_mode);
    apply_context_options(ctx, options);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }
    int result = json_schema_validate(data, schema, ctx);
    if (EG(exception)) {
        json_schema_context_free(ctx);
        RETURN_THROWS();
    }
    if (!result && (check_mode & JSON_SCHEMA_CHECK_MODE_EXCEPTIONS)) {
        json_schema_context_free(ctx);
        zend_throw_exception(json_schema_exception_ce, "JSON Schema validation failed", 0);
        RETURN_THROWS();
    }

    array_init(return_value);
    errors_to_array(ctx, return_value);

    json_schema_context_free(ctx);
}
/* }}} */

/* ============================================================================
 * Argument Info Definitions
 * ========================================================================== */

ZEND_BEGIN_ARG_INFO_EX(arginfo_json_schema_validator_construct, 0, 0, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, checkMode, IS_LONG, 0, "JsonSchema\\Constraint::CHECK_MODE_NORMAL")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_validate, 0, 2, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO(0, schema, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, checkMode, IS_LONG, 1, "null")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_is_valid, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_get_errors, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_reset, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_get_check_mode, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_set_check_mode, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, checkMode, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_set_ref_resolver, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, resolver, IS_CALLABLE, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validator_set_base_uri, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, baseUri, IS_STRING, 1)
ZEND_END_ARG_INFO()

/* Procedural API argument info */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validate, 0, 2, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO(0, schema, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, checkMode, IS_LONG, 0, "1")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_validate_with_errors, 0, 2, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO(0, schema, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, checkMode, IS_LONG, 0, "1")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_json_schema_get_errors, 0, 2, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO(0, schema, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, checkMode, IS_LONG, 0, "1")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()

/* ============================================================================
 * Method Entries
 * ========================================================================== */

static const zend_function_entry json_schema_validator_methods[] = {
    PHP_ME(JsonSchema_Validator, __construct, arginfo_json_schema_validator_construct, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, validate, arginfo_json_schema_validator_validate, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, isValid, arginfo_json_schema_validator_is_valid, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, getErrors, arginfo_json_schema_validator_get_errors, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, reset, arginfo_json_schema_validator_reset, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, getCheckMode, arginfo_json_schema_validator_get_check_mode, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, setCheckMode, arginfo_json_schema_validator_set_check_mode, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, setRefResolver, arginfo_json_schema_validator_set_ref_resolver, ZEND_ACC_PUBLIC)
    PHP_ME(JsonSchema_Validator, setBaseUri, arginfo_json_schema_validator_set_base_uri, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* ============================================================================
 * Module Functions
 * ========================================================================== */

static const zend_function_entry json_schema_functions[] = {
    PHP_FE(json_schema_validate, arginfo_json_schema_validate)
    PHP_FE(json_schema_validate_with_errors, arginfo_json_schema_validate_with_errors)
    PHP_FE(json_schema_get_errors, arginfo_json_schema_get_errors)
    PHP_FE_END
};

/* {{{ PHP_MINIT_FUNCTION */
PHP_MINIT_FUNCTION(json_schema)
{
    zend_class_entry ce;

    /* Register JsonSchema\Ext\Validator class (JsonSchema\Validator is left to justinrainbow/json-schema) */
    INIT_NS_CLASS_ENTRY(ce, "JsonSchema\\Ext", "Validator", json_schema_validator_methods);
    json_schema_validator_ce = zend_register_internal_class(&ce);
    json_schema_validator_ce->create_object = json_schema_validator_create_object;

    memcpy(&json_schema_validator_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    json_schema_validator_handlers.offset = offsetof(json_schema_validator_object, std);
    json_schema_validator_handlers.free_obj = json_schema_validator_free_object;
    json_schema_validator_handlers.get_gc = json_schema_validator_get_gc;
    json_schema_validator_handlers.clone_obj = json_schema_validator_clone_obj;

    /* Register Validator ERROR_* constants for jsonrainbow/json-schema compatibility */
    zend_declare_class_constant_long(json_schema_validator_ce, "ERROR_NONE", sizeof("ERROR_NONE") - 1, 0x00000000);
    zend_declare_class_constant_long(json_schema_validator_ce, "ERROR_ALL", sizeof("ERROR_ALL") - 1, 0xFFFFFFFF);
    zend_declare_class_constant_long(json_schema_validator_ce, "ERROR_DOCUMENT_VALIDATION", sizeof("ERROR_DOCUMENT_VALIDATION") - 1, 0x00000001);
    zend_declare_class_constant_long(json_schema_validator_ce, "ERROR_SCHEMA_VALIDATION", sizeof("ERROR_SCHEMA_VALIDATION") - 1, 0x00000002);
    zend_declare_class_constant_string(json_schema_validator_ce, "SCHEMA_MEDIA_TYPE", sizeof("SCHEMA_MEDIA_TYPE") - 1, "application/schema+json");

    /* Register JsonSchema\Constraint class (constants only) */
    INIT_NS_CLASS_ENTRY(ce, "JsonSchema", "Constraint", NULL);
    json_schema_constraint_ce = zend_register_internal_class(&ce);

    /* Register check mode constants */
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_NONE", sizeof("CHECK_MODE_NONE") - 1, JSON_SCHEMA_CHECK_MODE_NONE);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_NORMAL", sizeof("CHECK_MODE_NORMAL") - 1, JSON_SCHEMA_CHECK_MODE_NORMAL);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_TYPE_CAST", sizeof("CHECK_MODE_TYPE_CAST") - 1, JSON_SCHEMA_CHECK_MODE_TYPE_CAST);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_COERCE_TYPES", sizeof("CHECK_MODE_COERCE_TYPES") - 1, JSON_SCHEMA_CHECK_MODE_COERCE_TYPES);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_APPLY_DEFAULTS", sizeof("CHECK_MODE_APPLY_DEFAULTS") - 1, JSON_SCHEMA_CHECK_MODE_APPLY_DEFAULTS);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_EXCEPTIONS", sizeof("CHECK_MODE_EXCEPTIONS") - 1, JSON_SCHEMA_CHECK_MODE_EXCEPTIONS);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_DISABLE_FORMAT", sizeof("CHECK_MODE_DISABLE_FORMAT") - 1, JSON_SCHEMA_CHECK_MODE_DISABLE_FORMAT);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_EARLY_COERCE", sizeof("CHECK_MODE_EARLY_COERCE") - 1, JSON_SCHEMA_CHECK_MODE_EARLY_COERCE);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_ONLY_REQUIRED_DEFAULTS", sizeof("CHECK_MODE_ONLY_REQUIRED_DEFAULTS") - 1, JSON_SCHEMA_CHECK_MODE_ONLY_REQUIRED_DEFAULTS);
    zend_declare_class_constant_long(json_schema_constraint_ce, "CHECK_MODE_VALIDATE_SCHEMA", sizeof("CHECK_MODE_VALIDATE_SCHEMA") - 1, JSON_SCHEMA_CHECK_MODE_VALIDATE_SCHEMA);

    /* Register JsonSchema\Exception class */
    INIT_NS_CLASS_ENTRY(ce, "JsonSchema", "ValidationException", NULL);
    json_schema_exception_ce = zend_register_internal_class_ex(&ce, zend_ce_exception);

    return SUCCESS;
}
/* }}} */

/* {{{ PHP_MSHUTDOWN_FUNCTION */
PHP_MSHUTDOWN_FUNCTION(json_schema)
{
    return SUCCESS;
}
/* }}} */

/* {{{ PHP_MINFO_FUNCTION */
PHP_MINFO_FUNCTION(json_schema)
{
    php_info_print_table_start();
    php_info_print_table_header(2, "json_schema support", "enabled");
    php_info_print_table_row(2, "Version", PHP_JSON_SCHEMA_VERSION);
    php_info_print_table_row(2, "JSON Schema Draft Support", "Draft-04, Draft-06, Draft-07");
    php_info_print_table_end();
}
/* }}} */

/* {{{ json_schema_module_entry */
zend_module_entry json_schema_module_entry = {
    STANDARD_MODULE_HEADER,
    PHP_JSON_SCHEMA_EXTNAME,
    json_schema_functions,
    PHP_MINIT(json_schema),
    PHP_MSHUTDOWN(json_schema),
    NULL,  /* RINIT */
    NULL,  /* RSHUTDOWN */
    PHP_MINFO(json_schema),
    PHP_JSON_SCHEMA_VERSION,
    STANDARD_MODULE_PROPERTIES
};
/* }}} */

#ifdef COMPILE_DL_JSON_SCHEMA
#ifdef ZTS
ZEND_TSRMLS_CACHE_DEFINE()
#endif
ZEND_GET_MODULE(json_schema)
#endif
