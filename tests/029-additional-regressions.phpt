--TEST--
Additional regression tests from second review (private DTO, numeric boundaries, URI, reentrancy, canonical ids)
--EXTENSIONS--
json_schema
--FILE--
<?php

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

class PrivateDto
{
    public int $a = 1;
    private int $b = 2;
    protected int $c = 3;
}
ok(json_schema_validate(new PrivateDto(), ['type' => 'object', 'minProperties' => 1, 'maxProperties' => 1]), 'non-public DTO properties excluded from counts');
ok(json_schema_validate(new PrivateDto(), ['propertyNames' => ['maxLength' => 1]]), 'non-public DTO properties excluded from propertyNames');

$docs = ['doc.json' => (object) ['items' => [], 'additionalItems' => false]];
ok(!json_schema_validate([1, 2], ['$ref' => 'doc.json'], 0, ['resolver' => static fn($uri) => $docs[$uri] ?? null]), 'external stdClass items: [] is tuple');

$big = 9007199254740993;
ok(json_schema_validate($big, ['minimum' => 9007199254740992.0]), 'int64 and double mixed minimum');
ok(!json_schema_validate($big, ['maximum' => 9007199254740992.0]), 'int64 and double mixed maximum');
ok(json_schema_validate(PHP_INT_MIN, ['multipleOf' => -1]), 'PHP_INT_MIN multipleOf -1');
ok(json_schema_validate(PHP_INT_MIN + 1, ['multipleOf' => 2]) === false, 'PHP_INT_MIN + 1 is odd');

ok(!json_schema_validate('http://example.com/a#b#c', ['type' => 'string', 'format' => 'uri']), 'URI with multiple fragments');

$reentrant = new Validator();
$reentrant->setRefResolver(static function () use ($reentrant) {
    $reentrant->validate('x', ['type' => 'string']);
    return ['type' => 'integer'];
});
$ok = $reentrant->validate(1, ['$ref' => 'x.json']);
ok($ok && $reentrant->isValid() && $reentrant->getErrors() === [], 'reentrant validator state');

$canonicalDocs = [
    'http://example.test/models.json' => [
        '$id' => 'http://example.test/models.json',
        'components' => [
            'schemas' => [
                'User' => [
                    'type' => 'object',
                    'properties' => ['role' => ['$ref' => '#/components/schemas/Role']],
                    'required' => ['role'],
                ],
                'Role' => ['type' => 'string', 'enum' => ['admin']],
            ],
        ],
    ],
];
$canonical = ['$ref' => 'http://example.test/models.json#/components/schemas/User'];
$canonicalOptions = ['resolver' => static fn($uri) => $canonicalDocs[$uri] ?? null];
ok(json_schema_validate(['role' => 'admin'], $canonical, 0, $canonicalOptions)
    && !json_schema_validate(['role' => 'guest'], $canonical, 0, $canonicalOptions), 'OpenAPI components with canonical $id');

echo $failures === 0 ? "ALL PASS\n" : "FAILURES: {$failures}\n";
?>
--EXPECT--
non-public DTO properties excluded from counts: PASS
non-public DTO properties excluded from propertyNames: PASS
external stdClass items: [] is tuple: PASS
int64 and double mixed minimum: PASS
int64 and double mixed maximum: PASS
PHP_INT_MIN multipleOf -1: PASS
PHP_INT_MIN + 1 is odd: PASS
URI with multiple fragments: PASS
reentrant validator state: PASS
OpenAPI components with canonical $id: PASS
ALL PASS
