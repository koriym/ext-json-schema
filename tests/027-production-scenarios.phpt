--TEST--
Production-like validation scenarios: API payloads, multi-tenant refs, large schemas, recursive data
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

// 1. Production-like API payload with Draft-07 internal refs, formats, enums and patterns.
$apiSchema = [
    '$schema' => 'http://json-schema.org/draft-07/schema#',
    'type' => 'object',
    'definitions' => [
        'address' => [
            'type' => 'object',
            'properties' => [
                'zip' => ['type' => 'string', 'pattern' => '^[0-9]{5}$'],
                'country' => ['type' => 'string', 'minLength' => 2, 'maxLength' => 2],
            ],
            'required' => ['zip', 'country'],
            'additionalProperties' => false,
        ],
        'item' => [
            'type' => 'object',
            'properties' => [
                'sku' => ['type' => 'string', 'minLength' => 1],
                'qty' => ['type' => 'integer', 'minimum' => 1],
            ],
            'required' => ['sku', 'qty'],
            'additionalProperties' => false,
        ],
    ],
    'properties' => [
        'id' => ['type' => 'integer', 'minimum' => 1],
        'email' => ['type' => 'string', 'format' => 'email'],
        'role' => ['enum' => ['guest', 'user', 'admin']],
        'address' => ['$ref' => '#/definitions/address'],
        'items' => ['type' => 'array', 'items' => ['$ref' => '#/definitions/item'], 'minItems' => 1, 'uniqueItems' => true],
    ],
    'required' => ['id', 'email', 'role', 'items'],
    'additionalProperties' => false,
];
$validPayload = json_decode(json_encode([
    'id' => 42,
    'email' => 'alice@example.com',
    'role' => 'admin',
    'address' => ['zip' => '12345', 'country' => 'JP'],
    'items' => [['sku' => 'A-1', 'qty' => 2], ['sku' => 'B-2', 'qty' => 1]],
]));
$invalidPayload = json_decode(json_encode([
    'id' => 0,
    'email' => 'not-an-email',
    'role' => 'guest',
    'address' => ['zip' => 'abc', 'country' => 'Japan'],
    'items' => [['sku' => '', 'qty' => 0]],
    'extra' => true,
]));
$schemaObject = json_decode(json_encode($apiSchema), false);
ok(json_schema_validate($validPayload, $apiSchema) && json_schema_validate($validPayload, $schemaObject), 'api payload valid');
ok(!json_schema_validate($invalidPayload, $apiSchema) && !json_schema_validate($invalidPayload, $schemaObject), 'api payload invalid rejected');

// 2. Many external documents with anchors, relative refs and tenant isolation.
$base = 'https://schemas.example.test/';
$documents = [];
for ($i = 0; $i < 12; $i++) {
    $documents["{$base}doc{$i}.json"] = [
        '$id' => "{$base}doc{$i}.json",
        'definitions' => [
            'value' => ['type' => 'integer', 'minimum' => $i],
            'anchor' => ['$id' => "#value{$i}", 'type' => 'string', 'minLength' => $i],
        ],
        'type' => 'object',
        'properties' => [
            'v' => ['$ref' => '#/definitions/value'],
            's' => ['$ref' => "#value{$i}"],
        ],
        'required' => ['v', 's'],
        'additionalProperties' => false,
    ];
}
$documents[$base . 'tenantA/common.json'] = [
    '$id' => $base . 'tenantA/common.json',
    'type' => 'object',
    'properties' => ['tenant' => ['const' => 'A']],
    'required' => ['tenant'],
];
$documents[$base . 'tenantB/common.json'] = [
    '$id' => $base . 'tenantB/common.json',
    'type' => 'object',
    'properties' => ['tenant' => ['const' => 'B']],
    'required' => ['tenant'],
];
$refs = [];
for ($i = 0; $i < 12; $i++) {
    $refs["d{$i}"] = ['$ref' => "doc{$i}.json"];
}
$externalSchema = [
    '$schema' => 'http://json-schema.org/draft-07/schema#',
    'properties' => $refs + [
        'tenantA' => ['$ref' => 'tenantA/common.json'],
        'tenantB' => ['$ref' => 'tenantB/common.json'],
    ],
];
$valid = [];
$invalid = [];
for ($i = 0; $i < 12; $i++) {
    $valid["d{$i}"] = ['v' => $i, 's' => str_repeat('x', $i)];
    $invalid["d{$i}"] = ['v' => $i - 1, 's' => str_repeat('x', max(0, $i - 1))];
}
$valid['tenantA'] = ['tenant' => 'A'];
$valid['tenantB'] = ['tenant' => 'B'];
$invalid['tenantA'] = ['tenant' => 'B'];
$invalid['tenantB'] = ['tenant' => 'A'];
$options = [
    'baseUri' => $base . 'root.json',
    'resolver' => static fn(string $uri) => $documents[$uri] ?? null,
];
ok(json_schema_validate($valid, $externalSchema, 0, $options), 'external refs valid');
ok(!json_schema_validate($invalid, $externalSchema, 0, $options), 'external refs invalid rejected');

// 3. Large schema (500 properties).
$largeSchema = ['type' => 'object', 'properties' => [], 'additionalProperties' => false];
$largeData = [];
for ($i = 0; $i < 500; $i++) {
    $largeSchema['properties']["p{$i}"] = ['type' => 'integer', 'minimum' => 0];
    $largeData["p{$i}"] = $i;
}
ok(json_schema_validate($largeData, $largeSchema), 'large schema');

// 4. Recursive schema and nesting.
$recursiveSchema = [
    '$id' => 'https://schemas.example.test/node.json',
    'type' => 'object',
    'properties' => [
        'value' => ['type' => 'integer'],
        'child' => ['$ref' => 'https://schemas.example.test/node.json'],
    ],
    'required' => ['value'],
    'additionalProperties' => false,
];
$deep = ['value' => 0];
for ($i = 1; $i <= 60; $i++) {
    $deep = ['value' => $i, 'child' => $deep];
}
$deepInvalid = $deep;
$deepInvalid['child']['value'] = 'bad';
ok(json_schema_validate($deep, $recursiveSchema), 'recursive depth valid');
ok(!json_schema_validate($deepInvalid, $recursiveSchema), 'recursive depth invalid rejected');

// 5. Reusing a Validator instance clears errors and stays stable.
$validator = new Validator();
$validatorSchema = [
    'type' => 'object',
    'properties' => ['user' => ['type' => 'object', 'properties' => ['email' => ['type' => 'string', 'format' => 'email']], 'required' => ['email']]],
    'required' => ['user'],
];
$stable = true;
for ($i = 0; $i < 200; $i++) {
    if (!$validator->validate(['user' => ['email' => 'ok@example.com']], $validatorSchema) || $validator->getErrors() !== []) {
        $stable = false;
    }
    if ($validator->validate(['user' => ['email' => 'nope']], $validatorSchema) || $validator->getErrors() === []) {
        $stable = false;
    }
}
ok($stable, 'validator reuse');

// 6. Invalid schema and options handling.
$typeError = false;
$valueError = false;
try {
    json_schema_validate(1, ['type' => 'integer'], 0, ['draft' => 123]);
} catch (TypeError) {
    $typeError = true;
}
try {
    json_schema_validate(1, ['type' => 'integer'], 0, ['draft' => 'draft99']);
} catch (ValueError) {
    $valueError = true;
}
ok(!json_schema_validate(1, 'string') && $typeError && $valueError, 'error handling');

echo $failures === 0 ? "ALL PASS\n" : "FAILURES: {$failures}\n";
?>
--EXPECT--
api payload valid: PASS
api payload invalid rejected: PASS
external refs valid: PASS
external refs invalid rejected: PASS
large schema: PASS
recursive depth valid: PASS
recursive depth invalid rejected: PASS
validator reuse: PASS
error handling: PASS
ALL PASS
