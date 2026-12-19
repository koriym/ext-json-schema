--TEST--
Options array validation for resolver, baseUri and draft
--EXTENSIONS--
json_schema
--FILE--
<?php

use JsonSchema\Ext\Validator;

$schema = ['type' => 'integer'];
$invalidCases = [
    'options not array' => 'not-an-array',
    'resolver not callable' => ['resolver' => 123],
    'baseUri wrong type' => ['baseUri' => 123],
    'draft wrong type' => ['draft' => 123],
    'draft unknown' => ['draft' => 'draft99'],
];

foreach ($invalidCases as $name => $options) {
    try {
        json_schema_validate(1, $schema, 0, $options);
        echo "$name: FAIL (no exception)\n";
    } catch (Throwable $e) {
        echo "$name: " . get_class($e) . ': ' . $e->getMessage() . "\n";
    }
}

// Null options clear inherited baseUri and draft (auto detection).
$seen = null;
$validator = new Validator();
$validator->setBaseUri('http://example.test/base/');
$validator->validate(1, ['$ref' => 'a.json'], null, [
    'baseUri' => null,
    'draft' => null,
    'resolver' => static function (string $uri) use (&$seen): bool {
        $seen = $uri;
        return true;
    },
]);
echo 'cleared baseUri: ' . ($seen === 'a.json' ? 'PASS' : 'FAIL') . "\n";

$validator->setBaseUri('http://example.test/base/');
$validator->validate(1, ['$ref' => 'a.json'], null, [
    'resolver' => static function (string $uri) use (&$seen): bool {
        $seen = $uri;
        return true;
    },
]);
echo 'inherited baseUri: ' . ($seen === 'http://example.test/base/a.json' ? 'PASS' : 'FAIL') . "\n";
?>
--EXPECT--
options not array: TypeError: options must be an array
resolver not callable: TypeError: options['resolver'] must be callable or null
baseUri wrong type: TypeError: options['baseUri'] must be string or null
draft wrong type: TypeError: options['draft'] must be string or null
draft unknown: ValueError: options['draft'] must be one of draft4, draft6, draft7 (or 4, 6, 7)
cleared baseUri: PASS
inherited baseUri: PASS
