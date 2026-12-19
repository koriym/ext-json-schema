--TEST--
Regression tests for independent review findings (memory safety, patterns, refs, numeric, formats)
--EXTENSIONS--
json_schema
--FILE--
<?php

use JsonSchema\Constraint;
use JsonSchema\Ext\Validator;

$failures = 0;
function ok(bool $condition, string $name): void
{
    global $failures;
    echo $name . ': ' . ($condition ? 'PASS' : 'FAIL') . "\n";
    if (!$condition) {
        $failures++;
    }
}

// Validator clone must be independent and safe.
$validator = new Validator();
$validator->setCheckMode(Constraint::CHECK_MODE_NORMAL);
$clone = clone $validator;
$clone->setCheckMode(Constraint::CHECK_MODE_DISABLE_FORMAT);
ok($validator->getCheckMode() === Constraint::CHECK_MODE_NORMAL
    && $clone->getCheckMode() === Constraint::CHECK_MODE_DISABLE_FORMAT
    && $clone->validate(1, ['type' => 'integer'])
    && $clone->getErrors() === [], 'clone validator');

// CHECK_MODE_COERCE_TYPES must not mutate shared/copied arrays.
$shared = ['age' => '42'];
$copy = $shared;
$coerced = json_schema_validate($shared, ['properties' => ['age' => ['type' => 'integer']]], Constraint::CHECK_MODE_COERCE_TYPES);
$badStrings = ['nan', 'inf', '0x10', ' 42', '42x', ''];
$badStringsRejected = true;
foreach ($badStrings as $s) {
    if (json_schema_validate($s, ['type' => 'integer'], Constraint::CHECK_MODE_COERCE_TYPES)) {
        $badStringsRejected = false;
    }
}
ok($coerced && gettype($shared['age']) === 'string' && gettype($copy['age']) === 'string' && $badStringsRejected, 'coerce is non-mutating and strict');

// PCRE errors and delimiters must not bypass validation.
ok(!json_schema_validate("\xFF", ['type' => 'string', 'pattern' => '^a']), 'invalid utf8 pattern rejected');
ok(!json_schema_validate(str_repeat('a', 50) . 'b', ['type' => 'string', 'pattern' => '^(a+)+$']), 'backtracking failure rejected');
ok(json_schema_validate('https://example.com/', ['type' => 'string', 'pattern' => '^https://example\.com/']), 'pattern containing slash');
ok(!json_schema_validate("12345\n", ['type' => 'string', 'pattern' => '^[0-9]{5}$']), 'dollar does not match trailing newline');
ok(!json_schema_validate(['/api/users' => 'bad'], ['patternProperties' => ['^/api/' => ['type' => 'integer']]]), 'patternProperties slash');
$previousReporting = error_reporting(0);
ok(!json_schema_validate(['a' => 1], ['patternProperties' => ['(' => ['type' => 'integer']]]), 'invalid regex is not silently ignored');
error_reporting($previousReporting);

// Draft-06/07 numeric exclusive keywords can coexist with minimum/maximum.
ok(json_schema_validate(10, ['minimum' => 10, 'exclusiveMinimum' => 5]), 'minimum + numeric exclusiveMinimum');
ok(json_schema_validate(10, ['maximum' => 10, 'exclusiveMaximum' => 20]), 'maximum + numeric exclusiveMaximum');

// Typed DTO properties and PHP references in data/options.
class ReviewDto
{
    public string $name = 'Alice';
    public int $age = 30;
}
$refValue = -999;
$refData = ['a' => &$refValue];
$base = 'http://example.test/base/';
$refOptions = ['baseUri' => &$base];
ok(json_schema_validate(new ReviewDto(), [
    'type' => 'object',
    'properties' => ['name' => ['type' => 'string'], 'age' => ['type' => 'integer']],
    'required' => ['name', 'age'],
]), 'typed DTO properties');
ok(!json_schema_validate($refData, ['properties' => ['a' => ['minimum' => 10]]]), 'reference data is dereferenced');
ok(json_schema_validate('x', ['$ref' => 'a.json'], 0, $refOptions + ['resolver' => static fn() => true]), 'reference option is dereferenced');

// Shared schema arrays must keep their own $id scope.
$sharedSchema = ['properties' => ['a' => ['$ref' => 'target.json']]];
$tenantSchema = [
    'definitions' => [
        'a' => ['$id' => 'http://example.test/tenantA/', 'allOf' => [$sharedSchema]],
        'b' => ['$id' => 'http://example.test/tenantB/', 'allOf' => [$sharedSchema]],
    ],
    'allOf' => [['$ref' => '#/definitions/a']],
];
$seenTenant = null;
json_schema_validate(['a' => 1], $tenantSchema, 0, ['resolver' => static function (string $uri) use (&$seenTenant) {
    $seenTenant = $uri;
    return ['properties' => ['a' => ['type' => 'integer']]];
}]);
ok($seenTenant === 'http://example.test/tenantA/target.json', 'shared subschema keeps tenant base URI');

// Depth exhaustion must not be swallowed by combinators.
$loopSchema = ['definitions' => ['a' => ['$ref' => '#/definitions/a']], 'not' => ['$ref' => '#/definitions/a']];
ok(!json_schema_validate(1, $loopSchema), 'depth limit is fatal inside not');

// JSON arrays and objects are distinct values.
ok(json_schema_validate([[], (object)[]], ['uniqueItems' => true]), 'uniqueItems distinguishes [] and {}');
ok(!json_schema_validate([], ['const' => (object)[]]), 'const distinguishes [] and {}');
ok(!json_schema_validate([1, 2], ['const' => (object)['0' => 1, '1' => 2]]), 'const distinguishes list and numeric-key object');

// stdClass schemas keep items: {} and items: [] distinct.
$itemsEmptyArray = json_decode('{"items":[],"additionalItems":false}');
$itemsEmptyObject = json_decode('{"items":{},"additionalItems":false}');
ok(!json_schema_validate([1, 2], $itemsEmptyArray), 'items: [] is an empty tuple');
ok(json_schema_validate([1, 2], $itemsEmptyObject), 'items: {} is an empty schema');

// Resolver errors and negative caching.
$resolverCalls = 0;
json_schema_validate([1, 2, 3, 4, 5], ['type' => 'array', 'items' => ['$ref' => 'missing.json']], 0, [
    'resolver' => static function () use (&$resolverCalls) {
        $resolverCalls++;
        return null;
    },
]);
ok($resolverCalls === 1, 'unresolved URI is cached');

$exceptionValidator = new Validator();
$exceptionValidator->setCheckMode(Constraint::CHECK_MODE_EXCEPTIONS);
$exceptionValidator->setRefResolver(static function () {
    throw new RuntimeException('Resolver error');
});
$message = null;
try {
    $exceptionValidator->validate(1, ['$ref' => 'x.json']);
} catch (Throwable $e) {
    $message = $e->getMessage();
}
ok($message === 'Resolver error', 'resolver exception is preserved');

$proceduralException = null;
try {
    json_schema_validate(1, ['type' => 'string'], Constraint::CHECK_MODE_EXCEPTIONS);
} catch (JsonSchema\ValidationException $e) {
    $proceduralException = $e->getMessage();
}
ok($proceduralException === 'JSON Schema validation failed', 'procedural exception mode');

// Cyclic Validator closures must be collectable.
for ($i = 0; $i < 200; $i++) {
    $v = new Validator();
    $resolver = static function () use ($v) {
        return true;
    };
    $v->setRefResolver($resolver);
    unset($resolver, $v);
}
ok(gc_collect_cycles() > 0, 'validator GC collects cyclic closures');

// External document with custom containers (OpenAPI components/schemas).
$documents = [
    'http://example.test/models.json' => [
        'components' => [
            'schemas' => [
                'User' => [
                    'type' => 'object',
                    'properties' => ['role' => ['$ref' => '#/components/schemas/Role']],
                    'required' => ['role'],
                ],
                'Role' => ['type' => 'string', 'enum' => ['admin', 'user']],
            ],
        ],
    ],
];
$openApiSchema = ['$ref' => 'http://example.test/models.json#/components/schemas/User'];
$openApiOptions = ['resolver' => static fn(string $uri) => $documents[$uri] ?? null];
ok(json_schema_validate(['role' => 'admin'], $openApiSchema, 0, $openApiOptions)
    && !json_schema_validate(['role' => 'guest'], $openApiSchema, 0, $openApiOptions), 'OpenAPI components ref');

// RFC 3986 dot segments preserve trailing slashes.
$seenUris = [];
$capture = static function (string $uri) use (&$seenUris) {
    $seenUris[] = $uri;
    return true;
};
json_schema_validate(1, ['$ref' => '..'], 0, ['baseUri' => 'http://a/b/c/d', 'resolver' => $capture]);
json_schema_validate(1, ['$ref' => '.'], 0, ['baseUri' => 'http://a/b/c/d', 'resolver' => $capture]);
json_schema_validate(1, ['$ref' => '../../c.json'], 0, ['baseUri' => 'http://a/b/c/d', 'resolver' => $capture]);
ok($seenUris === ['http://a/b/', 'http://a/b/c/', 'http://a/c.json'], 'RFC 3986 dot segments');

// Long JSON Pointer tokens and strict array indices.
$longKey = str_repeat('a', 300);
$longSchema = ['definitions' => [$longKey => ['type' => 'integer']], 'properties' => ['x' => ['$ref' => '#/definitions/' . $longKey]]];
ok(json_schema_validate(['x' => 1], $longSchema), 'JSON Pointer token longer than 255 bytes');
$indexSchema = ['allOf' => [['type' => 'integer']]];
ok(json_schema_validate(1, ['$ref' => '#/allOf/0'] + $indexSchema)
    && !json_schema_validate(1, ['$ref' => '#/allOf/00'] + $indexSchema), 'JSON Pointer strict array index');

// 64-bit integer precision and non-finite numbers.
$big = 9007199254740993;
ok(json_schema_validate($big, ['exclusiveMinimum' => 9007199254740992]), '64-bit exclusiveMinimum precision');
ok(!json_schema_validate($big, ['maximum' => 9007199254740992]), '64-bit maximum precision');
ok(!json_schema_validate(NAN, ['type' => 'number', 'minimum' => 10, 'maximum' => 20]), 'NAN rejected as number');

// Nested error property paths include the parent path.
$nested = json_schema_validate_with_errors(['user' => ['address' => ['extra' => 1]]], [
    'properties' => ['user' => ['properties' => ['address' => ['required' => ['zip'], 'additionalProperties' => false]]]],
]);
ok(($nested['errors'][0]['property'] ?? '') === 'user.address.zip', 'nested error property path');

// Format validation.
$formatCases = [
    ['date', '2024-02-31', false],
    ['date', '2024-01-1X', false],
    ['time', '12:30:45GARBAGE', false],
    ['time', '22:59:60Z', false],
    ['time', '23:59:60Z', true],
    ['email', "a@b\0@c", false],
    ['email', 'user@xn--9n2bp8q.com', true],
    ['ipv4', '+1.+2.+3.+4', false],
    ['ipv4', "1.2.3.4\0junk", false],
    ['ipv6', 'a:b:c', false],
    ['ipv6', '::ffff:192.0.2.1', true],
    ['uri', 'mailto:a@b.com', true],
    ['uri', 'http://example.com/a#b#c', false],
    ['uri-reference', '/relative/path', true],
    ['hostname', 'xn--9n2bp8q.com', true],
    ['hostname', 'ab--cd.example.com', false],
    ['hostname', 'XN--aa---o47jg78q', false],
];
$formatsOk = true;
foreach ($formatCases as [$format, $value, $expected]) {
    if (json_schema_validate($value, ['type' => 'string', 'format' => $format]) !== $expected) {
        $formatsOk = false;
    }
}
ok($formatsOk, 'format validation');

// Additional edge-case regressions:
// 1. Private/protected DTO properties are excluded from property counts and comparisons.
class SecretReviewDto
{
    public string $name = 'Alice';
    private string $secret = 'hidden';
}
ok(json_schema_validate(new SecretReviewDto(), ['type' => 'object', 'maxProperties' => 1, 'minProperties' => 1]), 'private DTO properties excluded from count');

// 2. patternProperties backtrack limit fails safely and invalid regex uses pattern constraint.
$prevLimit = ini_get('pcre.backtrack_limit');
ini_set('pcre.backtrack_limit', '10');
ok(!json_schema_validate([str_repeat('a', 50) . 'b' => 'bad'], ['patternProperties' => ['^(a+)+$' => ['type' => 'integer']]]), 'patternProperties backtrack error fails');
ini_set('pcre.backtrack_limit', (string) $prevLimit);

$previousReporting = error_reporting(0);
$badPatternResult = json_schema_validate_with_errors(['a' => 1], ['patternProperties' => ['(' => ['type' => 'integer']]]);
error_reporting($previousReporting);
ok(!$badPatternResult['valid'] && ($badPatternResult['errors'][0]['constraint'] ?? '') === 'pattern', 'invalid patternProperties reports pattern constraint');

// 3. Internal stdClass marker never leaks via JSON Pointer.
ok(!json_schema_validate('anything', json_decode('{"$ref":"#/%00json_schema_empty_object"}')), 'internal marker blocked in JSON Pointer');

// 4. stdClass schema dependencies with numeric key "0" stays a schema dependency.
ok(!json_schema_validate((object)['a' => 1, 'foo' => 1], json_decode('{"dependencies":{"a":{"0":"foo","required":["b"]}}}')), 'stdClass dependencies numeric key stays schema');

// 5. External stdClass schema preserves items: [] even when root schema is a PHP array.
$extEmptyTuple = json_decode('{"items":[],"additionalItems":false}');
ok(!json_schema_validate([1, 2], ['$ref' => 'ext-tuple.json'], 1, ['resolver' => static fn() => $extEmptyTuple]), 'external stdClass items: [] is empty tuple');

// 6. OpenAPI external doc with canonical $id resolves components/schemas relative refs against $id.
$canonicalOapiDoc = [
    '$id' => 'https://canonical.test/v2/models.json',
    'components' => ['schemas' => ['User' => ['properties' => ['a' => ['$ref' => 'addr.json']]]]],
];
$seenCanonical = [];
ok(json_schema_validate(['a' => 1], ['$ref' => 'https://fetch.test/models.json#/components/schemas/User'], 1, [
    'resolver' => static function (string $uri) use ($canonicalOapiDoc, &$seenCanonical) {
        $seenCanonical[] = $uri;
        return $uri === 'https://fetch.test/models.json' ? $canonicalOapiDoc : ['type' => 'integer'];
    },
]) && $seenCanonical === ['https://fetch.test/models.json', 'https://canonical.test/v2/addr.json'], 'OpenAPI external canonical $id');

// 7. Mixed 64-bit int vs double comparison and PHP_INT_MIN multipleOf -1 safety.
ok(json_schema_validate(9007199254740993, ['exclusiveMinimum' => 9007199254740992.0]), 'mixed 64-bit int vs double precision');
ok(json_schema_validate(PHP_INT_MIN, ['multipleOf' => -1]), 'PHP_INT_MIN multipleOf -1 safe');

// 8. Re-entrant Validator::validate inside resolver does not corrupt outer errors.
$reentrant = new Validator();
$reentrant->setRefResolver(static function (string $uri) use ($reentrant) {
    if ($uri === 'outer.json') {
        $reentrant->validate('bad', ['type' => 'integer']);
        return ['type' => 'string'];
    }
    return null;
});
$reentrantOk = $reentrant->validate('hi', ['$ref' => 'outer.json']);
ok($reentrantOk && $reentrant->isValid() && $reentrant->getErrors() === [], 're-entrant validate keeps outer error state');

// 9. Type coercion supports type union arrays and rejects non-int checkMode on Validator::validate.
ok(json_schema_validate('42', ['type' => ['integer', 'null'], 'minimum' => 40], Constraint::CHECK_MODE_COERCE_TYPES), 'coerce union type');
$badCheckModeThrew = false;
try {
    $validator->validate(1, ['type' => 'integer'], 'not-an-int');
} catch (TypeError) {
    $badCheckModeThrew = true;
}
ok($badCheckModeThrew, 'Validator::validate rejects non-int checkMode');

echo $failures === 0 ? "ALL PASS\n" : "FAILURES: {$failures}\n";
?>
--EXPECT--
clone validator: PASS
coerce is non-mutating and strict: PASS
invalid utf8 pattern rejected: PASS
backtracking failure rejected: PASS
pattern containing slash: PASS
dollar does not match trailing newline: PASS
patternProperties slash: PASS
invalid regex is not silently ignored: PASS
minimum + numeric exclusiveMinimum: PASS
maximum + numeric exclusiveMaximum: PASS
typed DTO properties: PASS
reference data is dereferenced: PASS
reference option is dereferenced: PASS
shared subschema keeps tenant base URI: PASS
depth limit is fatal inside not: PASS
uniqueItems distinguishes [] and {}: PASS
const distinguishes [] and {}: PASS
const distinguishes list and numeric-key object: PASS
items: [] is an empty tuple: PASS
items: {} is an empty schema: PASS
unresolved URI is cached: PASS
resolver exception is preserved: PASS
procedural exception mode: PASS
validator GC collects cyclic closures: PASS
OpenAPI components ref: PASS
RFC 3986 dot segments: PASS
JSON Pointer token longer than 255 bytes: PASS
JSON Pointer strict array index: PASS
64-bit exclusiveMinimum precision: PASS
64-bit maximum precision: PASS
NAN rejected as number: PASS
nested error property path: PASS
format validation: PASS
private DTO properties excluded from count: PASS
patternProperties backtrack error fails: PASS
invalid patternProperties reports pattern constraint: PASS
internal marker blocked in JSON Pointer: PASS
stdClass dependencies numeric key stays schema: PASS
external stdClass items: [] is empty tuple: PASS
OpenAPI external canonical $id: PASS
mixed 64-bit int vs double precision: PASS
PHP_INT_MIN multipleOf -1 safe: PASS
re-entrant validate keeps outer error state: PASS
coerce union type: PASS
Validator::validate rejects non-int checkMode: PASS
ALL PASS
