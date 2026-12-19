--TEST--
Base URI resolution when the base URI has no path or a query string
--EXTENSIONS--
json_schema
--FILE--
<?php

function resolve_uri_for(array $options, array $schema, mixed $data, ?string &$seen): bool
{
    $seen = null;
    $options['resolver'] = static function (string $uri) use (&$seen): array {
        $seen = $uri;
        return ['type' => 'integer'];
    };
    return json_schema_validate($data, $schema, 0, $options);
}

$cases = [
    ['baseUri' => 'http://example.com', 'schema' => ['$ref' => 'a.json'], 'data' => 1, 'expect' => 'http://example.com/a.json'],
    ['baseUri' => 'http://example.com/', 'schema' => ['$ref' => 'a.json'], 'data' => 1, 'expect' => 'http://example.com/a.json'],
    ['baseUri' => 'http://example.com?x=1', 'schema' => ['$ref' => 'a.json'], 'data' => 1, 'expect' => 'http://example.com/a.json'],
    ['baseUri' => 'https://example.com:8443/dir/sub/', 'schema' => ['$ref' => '../b.json'], 'data' => 1, 'expect' => 'https://example.com:8443/dir/b.json'],
];

foreach ($cases as $case) {
    $valid = resolve_uri_for(['baseUri' => $case['baseUri']], $case['schema'], $case['data'], $seen);
    printf("%s + %s => %s (%s)\n",
        $case['baseUri'],
        $case['schema']['$ref'],
        $seen ?? 'null',
        $valid === true && $seen === $case['expect'] ? 'PASS' : 'FAIL'
    );
}

// Host-only $id as the base URI for a relative reference
$seen = null;
$schema = [
    '$id' => 'http://example.com',
    'properties' => ['a' => ['$ref' => 'child.json']],
];
$valid = json_schema_validate(['a' => 1], $schema, 0, [
    'resolver' => static function (string $uri) use (&$seen): array {
        $seen = $uri;
        return ['type' => 'integer'];
    },
]);
printf("\$id host-only base + child.json => %s (%s)\n",
    $seen ?? 'null',
    $valid === true && $seen === 'http://example.com/child.json' ? 'PASS' : 'FAIL'
);
?>
--EXPECT--
http://example.com + a.json => http://example.com/a.json (PASS)
http://example.com/ + a.json => http://example.com/a.json (PASS)
http://example.com?x=1 + a.json => http://example.com/a.json (PASS)
https://example.com:8443/dir/sub/ + ../b.json => https://example.com:8443/dir/b.json (PASS)
$id host-only base + child.json => http://example.com/child.json (PASS)
