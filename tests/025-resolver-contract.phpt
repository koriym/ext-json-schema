--TEST--
Resolver contract: fully resolved URI is passed once and no raw relative fallback occurs
--EXTENSIONS--
json_schema
--FILE--
<?php

$docs = ['http://example.test/schemas/child.json' => ['type' => 'integer']];
$calls = [];
$resolver = static function (string $uri, string $baseUri, string $rawRef) use (&$calls, $docs) {
    $calls[] = [$uri, $baseUri, $rawRef];
    return $docs[$uri] ?? null;
};

$schema = ['type' => 'object', 'properties' => ['a' => ['$ref' => 'child.json']]];
$valid = json_schema_validate(['a' => 1], $schema, 0, [
    'baseUri' => 'http://example.test/schemas/',
    'resolver' => $resolver,
]);
echo 'valid: ' . ($valid ? 'true' : 'false') . "\n";
echo 'calls: ' . count($calls) . "\n";
echo 'uri=' . ($calls[0][0] ?? '-') . "\n";
echo 'base=' . ($calls[0][1] ?? '-') . "\n";
echo 'rawRef=' . ($calls[0][2] ?? '-') . "\n";

// A relative filename that only exists at another base must not be used as a fallback.
$relativeOnly = ['user.json' => ['type' => 'object', 'required' => ['name']]];
$fallbackCalls = [];
$resolver2 = static function (string $uri) use (&$fallbackCalls, $relativeOnly) {
    $fallbackCalls[] = $uri;
    return $relativeOnly[$uri] ?? null;
};
$valid = json_schema_validate(['name' => 'x'], ['$ref' => 'user.json'], 0, [
    'baseUri' => 'http://example.test/tenants/b/',
    'resolver' => $resolver2,
]);
echo 'tenant fallback blocked: ' . (!$valid && $fallbackCalls === ['http://example.test/tenants/b/user.json'] ? 'PASS' : 'FAIL') . "\n";
?>
--EXPECT--
valid: true
calls: 1
uri=http://example.test/schemas/child.json
base=http://example.test/schemas/
rawRef=child.json
tenant fallback blocked: PASS
