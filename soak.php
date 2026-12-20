<?php

declare(strict_types=1);

/**
 * Production-like soak test for the json_schema extension.
 *
 * Runs repeated validations with realistic API payloads, 32 external documents,
 * multi-tenant isolation, large schemas, recursive data and Validator reuse.
 *
 * Usage:
 *   php soak.php [--quick] [--iterations=2000]
 *   JSON_SCHEMA_EXTENSION=./modules/json_schema.so php soak.php --quick
 */

if (!extension_loaded('json_schema')) {
    $module = getenv('JSON_SCHEMA_EXTENSION') ?: __DIR__ . '/modules/json_schema.so';
    if (PHP_SAPI === 'cli' && is_file($module)) {
        $command = array_merge(
            [PHP_BINARY, '-d', 'extension=' . $module, __FILE__],
            array_slice($argv, 1)
        );
        passthru(implode(' ', array_map('escapeshellarg', $command)), $exitCode);
        exit($exitCode);
    }
    fwrite(STDERR, "json_schema extension is not loaded\n");
    exit(2);
}

$iterations = 2000;
foreach ($argv as $arg) {
    if (str_starts_with($arg, '--iterations=')) {
        $iterations = max(1, (int) substr($arg, strlen('--iterations=')));
    }
    if ($arg === '--quick') {
        $iterations = 250;
    }
}

$failures = 0;
$checks = 0;

function check(bool $condition, string $message): void
{
    global $failures, $checks;
    $checks++;
    if (!$condition) {
        $failures++;
        fwrite(STDERR, "FAIL: {$message}\n");
    }
}

function report(string $name, callable $scenario): void
{
    $start = hrtime(true);
    $before = memory_get_usage();
    $scenario();
    $after = memory_get_usage();
    $ms = (hrtime(true) - $start) / 1e6;
    printf("%-28s %8.1f ms  memory %+d bytes\n", $name, $ms, $after - $before);
}

/** @param array<string,mixed> $schema */
function validateBoth(mixed $data, array $schema, array $options = []): bool
{
    return json_schema_validate($data, $schema, 0, $options);
}

// 1. Production-like API payload (Draft-07, internal refs, formats, enums, patterns)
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
        'lineItem' => [
            'type' => 'object',
            'properties' => [
                'sku' => ['type' => 'string', 'minLength' => 1],
                'qty' => ['type' => 'integer', 'minimum' => 1],
                'price' => ['type' => 'number', 'exclusiveMinimum' => 0],
            ],
            'required' => ['sku', 'qty', 'price'],
            'additionalProperties' => false,
        ],
    ],
    'properties' => [
        'id' => ['type' => 'integer', 'minimum' => 1],
        'name' => ['type' => 'string', 'minLength' => 1, 'maxLength' => 100],
        'email' => ['type' => 'string', 'format' => 'email'],
        'role' => ['enum' => ['guest', 'user', 'admin']],
        'address' => ['$ref' => '#/definitions/address'],
        'items' => [
            'type' => 'array',
            'items' => ['$ref' => '#/definitions/lineItem'],
            'minItems' => 1,
            'uniqueItems' => true,
        ],
        'notes' => ['type' => ['string', 'null']],
        'metadata' => [
            'type' => 'object',
            'patternProperties' => ['^x-' => ['type' => 'string']],
            'additionalProperties' => false,
        ],
    ],
    'required' => ['id', 'name', 'email', 'role', 'items'],
    'additionalProperties' => false,
];

$validPayloadJson = json_encode([
    'id' => 42,
    'name' => 'Alice',
    'email' => 'alice@example.com',
    'role' => 'admin',
    'address' => ['zip' => '12345', 'country' => 'JP'],
    'items' => [
        ['sku' => 'A-1', 'qty' => 2, 'price' => 9.99],
        ['sku' => 'B-2', 'qty' => 1, 'price' => 4.5],
    ],
    'notes' => null,
    'metadata' => ['x-trace' => 'abc'],
], JSON_THROW_ON_ERROR);

$invalidPayloadJson = json_encode([
    'id' => 0,
    'name' => '',
    'email' => 'not-an-email',
    'role' => 'guest',
    'address' => ['zip' => 'abc', 'country' => 'Japan'],
    'items' => [
        ['sku' => 'A-1', 'qty' => 0, 'price' => -1],
        ['sku' => 'A-1', 'qty' => 1, 'price' => 2],
        ['sku' => 'A-1', 'qty' => 1, 'price' => 2],
    ],
    'unknown' => true,
], JSON_THROW_ON_ERROR);

report('api-payload', static function () use ($apiSchema, $validPayloadJson, $invalidPayloadJson, $iterations): void {
    $validData = json_decode($validPayloadJson);
    $invalidData = json_decode($invalidPayloadJson);
    $schemaObject = json_decode(json_encode($apiSchema), false);
    for ($i = 0; $i < $iterations; $i++) {
        check(validateBoth($validData, $apiSchema), "api payload valid failed at {$i}");
        check(!validateBoth($invalidData, $apiSchema), "api payload invalid failed at {$i}");
        if (($i % 50) === 0) {
            check(json_schema_validate($validData, $schemaObject), "stdClass schema valid failed at {$i}");
            check(!json_schema_validate($invalidData, $schemaObject), "stdClass schema invalid failed at {$i}");
        }
    }
});

// 2. Many external documents, anchors, relative refs and multi-tenant isolation
$base = 'https://schemas.example.test/';
$documents = [];
for ($i = 0; $i < 30; $i++) {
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

$rootRefs = [];
for ($i = 0; $i < 30; $i++) {
    $rootRefs["d{$i}"] = ['$ref' => "doc{$i}.json"];
}
$externalSchema = [
    '$schema' => 'http://json-schema.org/draft-07/schema#',
    'properties' => $rootRefs + [
        'tenantA' => ['$ref' => 'tenantA/common.json'],
        'tenantB' => ['$ref' => 'tenantB/common.json'],
    ],
];
$externalValid = [];
$externalInvalid = [];
for ($i = 0; $i < 30; $i++) {
    $externalValid["d{$i}"] = ['v' => $i, 's' => str_repeat('x', $i)];
    $externalInvalid["d{$i}"] = ['v' => $i - 1, 's' => str_repeat('x', max(0, $i - 1))];
}
$externalValid['tenantA'] = ['tenant' => 'A'];
$externalValid['tenantB'] = ['tenant' => 'B'];
$externalInvalid['tenantA'] = ['tenant' => 'B'];
$externalInvalid['tenantB'] = ['tenant' => 'A'];

$resolver = static function (string $uri) use ($documents): ?array {
    return $documents[$uri] ?? null;
};

report('external-docs-32', static function () use ($externalSchema, $externalValid, $externalInvalid, $resolver, $iterations): void {
    $options = ['baseUri' => 'https://schemas.example.test/root.json', 'resolver' => $resolver];
    $rounds = max(1, (int) ($iterations / 20));
    for ($i = 0; $i < $rounds; $i++) {
        check(validateBoth($externalValid, $externalSchema, $options), "external valid failed at {$i}");
        check(!validateBoth($externalInvalid, $externalSchema, $options), "external invalid failed at {$i}");
    }
});

// 3. Large schema (1,000 properties) and large arrays
$largeSchema = ['$schema' => 'http://json-schema.org/draft-07/schema#', 'type' => 'object', 'properties' => [], 'additionalProperties' => false];
$largeData = [];
for ($i = 0; $i < 1000; $i++) {
    $largeSchema['properties']["p{$i}"] = ['type' => 'integer', 'minimum' => 0];
    $largeData["p{$i}"] = $i;
}
report('large-schema-1000', static function () use ($largeSchema, $largeData): void {
    for ($i = 0; $i < 20; $i++) {
        check(validateBoth($largeData, $largeSchema), "large schema failed at {$i}");
    }
});

// 4. Recursive schema and nested data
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
$deepValid = ['value' => 0];
$deepInvalid = ['value' => 0];
for ($i = 1; $i <= 100; $i++) {
    $deepValid = ['value' => $i, 'child' => $deepValid];
    $deepInvalid = ['value' => $i, 'child' => $deepInvalid];
}
$deepInvalid['child']['value'] = 'bad';
report('recursive-depth-100', static function () use ($recursiveSchema, $deepValid, $deepInvalid): void {
    for ($i = 0; $i < 100; $i++) {
        check(validateBoth($deepValid, $recursiveSchema), "recursive valid failed at {$i}");
        check(!validateBoth($deepInvalid, $recursiveSchema), "recursive invalid failed at {$i}");
    }
});

// 5. Same Validator instance repeatedly, error state reset and error shape
$validatorSchema = [
    'type' => 'object',
    'properties' => [
        'user' => [
            'type' => 'object',
            'properties' => ['email' => ['type' => 'string', 'format' => 'email']],
            'required' => ['email'],
        ],
    ],
    'required' => ['user'],
];
$validator = new JsonSchema\Ext\Validator();
$lastError = null;
report('validator-reuse', static function () use ($validator, $validatorSchema, $iterations, &$lastError): void {
    for ($i = 0; $i < $iterations; $i++) {
        $ok = $validator->validate(['user' => ['email' => 'ok@example.com']], $validatorSchema);
        check($ok && $validator->isValid() && $validator->getErrors() === [], "validator valid failed at {$i}");
        $bad = $validator->validate(['user' => ['email' => 'nope']], $validatorSchema);
        check(!$bad && !$validator->isValid() && count($validator->getErrors()) > 0, "validator invalid failed at {$i}");
        $lastError = $validator->getErrors()[0] ?? null;
    }
});
check(is_array($lastError) && isset($lastError['property'], $lastError['pointer'], $lastError['message'], $lastError['constraint']), 'error shape mismatch');
check(($lastError['pointer'] ?? '') !== '', 'error pointer is empty');

// 6. Invalid schemas/options fail deterministically
report('error-handling', static function (): void {
    check(!json_schema_validate(1, 'string'), 'invalid schema string should fail');
    check(!json_schema_validate(1, new ArrayObject(['type' => 'integer'])), 'non-stdClass object schema should fail');
    check(!json_schema_validate(1, ['$ref' => 'missing.json'], 0, ['resolver' => static fn() => null]), 'missing ref should fail');

    foreach ([
        [['resolver' => 123], TypeError::class],
        [['baseUri' => 123], TypeError::class],
        [['draft' => 123], TypeError::class],
        [['draft' => 'draft99'], ValueError::class],
    ] as [$options, $class]) {
        $thrown = null;
        try {
            json_schema_validate(1, ['type' => 'integer'], 0, $options);
        } catch (Throwable $e) {
            $thrown = $e;
        }
        check($thrown instanceof $class, 'expected ' . $class . ', got ' . ($thrown ? get_class($thrown) : 'none'));
    }
});

printf("iterations=%d checks=%d failures=%d peak_memory=%d\n", $iterations, $checks, $failures, memory_get_peak_usage());
exit($failures === 0 ? 0 : 1);
