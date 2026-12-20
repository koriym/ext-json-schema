# ext-json-schema

High-performance JSON Schema validator for PHP as a native extension, installable with [PIE](https://github.com/php/pie).

[![Build and Test PHP Extension](https://github.com/koriym/ext-json-schema/actions/workflows/build.yml/badge.svg?branch=1.x)](https://github.com/koriym/ext-json-schema/actions/workflows/build.yml)

## Features

- **JSON Schema Draft-04/06/07** support
- **2365/2365 tests passed** from [JSON Schema Test Suite](https://github.com/json-schema-org/JSON-Schema-Test-Suite) (0 skipped, array and `stdClass` schemas)
- **[jsonrainbow/json-schema](https://github.com/jsonrainbow/json-schema) compatible** API
- Complete Draft-04/06/07 `$ref` support with local, relative, absolute, URN, anchor, and resolver-backed remote references
- Native C implementation for performance

## Requirements

- PHP 8.1–8.6
- A C compiler and PHP build tools (`phpize`, `make`) when installing from source
- PIE on Windows requires prebuilt DLL release assets; prebuilt Windows binaries are not currently published

## Installation

### PIE (Recommended)

[PIE](https://github.com/php/pie) is the PHP Installer for Extensions.

```bash
curl -sSL -o pie.phar https://github.com/php/pie/releases/latest/download/pie.phar
php pie.phar install koriym/json-schema
```

Once a version is tagged on Packagist, PIE installs the matching release. To try this repository before the first tagged release, build from a temporary copy (running PIE against the working tree with a path repository lets `phpize --clean` delete `tests/*.php`):

```bash
tmp=$(mktemp -d)
git archive HEAD | tar -x -C "$tmp"
php pie.phar repository:add path "$tmp"
php pie.phar build 'koriym/json-schema:*@dev'
```

Then enable the extension in your `php.ini` if PIE did not do so automatically:

```ini
extension=json_schema
```

### Manual Build

```bash
git clone https://github.com/koriym/ext-json-schema.git
cd ext-json-schema
phpize
./configure
make
sudo make install
```

Add to your `php.ini`:

```ini
extension=json_schema.so
```

### PHP Adapter (Legacy)

The `ValidatorAdapter` that provides a jsonrainbow/json-schema compatible API remains in `src/` from the legacy Composer package `koriym/ext-json-schema`. PIE extension packages use `type: php-ext` and cannot be required as a Composer library; use the legacy package or split the adapter into its own repository if you need it as a Composer dependency.

## Usage

### Procedural API

```php
$data = ['name' => 'John', 'age' => 30];
$schema = [
    'type' => 'object',
    'properties' => [
        'name' => ['type' => 'string'],
        'age' => ['type' => 'integer', 'minimum' => 0]
    ],
    'required' => ['name']
];

if (json_schema_validate($data, $schema)) {
    echo "Valid!";
}
```

For remote references, provide a resolver callback through the optional options array:

```php
$valid = json_schema_validate($data, $schema, JsonSchema\Constraint::CHECK_MODE_NORMAL, [
    'baseUri' => 'http://example.com/schemas/root.json',
    'draft' => 'draft7',
    'resolver' => static function (string $uri, string $baseUri, string $rawRef): array|bool|null {
        // $uri     - fully resolved absolute URI of the schema to fetch (use for lookup)
        // $baseUri - base URI of the document that contains the $ref
        // $rawRef  - the original $ref string exactly as written in the schema
        // Return the schema array (or stdClass object) for $uri, a boolean schema
        // (true = always valid, false = always invalid), or null when the reference
        // cannot be resolved. The resolver is called once per document with the
        // fully resolved URI; raw relative names are not retried.
        return $schemas[$uri] ?? null;
    },
]);
```

Array schemas can also be passed as `stdClass` objects, as returned by `json_decode()`.

### OOP API

```php
$validator = new JsonSchema\Ext\Validator();
$validator->validate($data, $schema);

if ($validator->isValid()) {
    echo "Valid!";
} else {
    print_r($validator->getErrors());
}
```

### jsonrainbow/json-schema Compatible Adapter

For projects using [jsonrainbow/json-schema](https://github.com/jsonrainbow/json-schema), use `ValidatorAdapter` for a drop-in replacement:

```php
use JsonSchema\ValidatorAdapter;

$validator = new ValidatorAdapter();
$validator->validate($data, $schema);

// Same API as jsonrainbow/json-schema
$validator->isValid();
$validator->getErrors();    // Compatible error format
$validator->numErrors();
$validator->reset();
```

Schemas can be arrays, `stdClass` objects (`json_decode()` default), or booleans. A value in a schema position that is none of these is reported as a validation error.

## Breaking Changes

- The OOP class is renamed from `JsonSchema\Validator` to `JsonSchema\Ext\Validator`. The extension no longer registers `JsonSchema\Validator`, so loading it does not replace the class of the same name in jsonrainbow/json-schema.
- Invalid schemas (for example a string or `null`) now fail validation instead of passing.
- The package type is now `php-ext` for PIE (`koriym/json-schema`) instead of a PECL extension or Composer library.
- The `$ref` resolver is only called with the fully resolved absolute URI. The previous raw relative-name fallback has been removed.
- Option types are validated: invalid `resolver`, `baseUri`, or `draft` types throw `TypeError`; unknown draft names throw `ValueError`.
- `CHECK_MODE_COERCE_TYPES` validates with a temporary converted value and no longer mutates the caller's data (COW/OPcache safe).
- The OOP class is `JsonSchema\Ext\Validator`; `JsonSchema\Constraint` and `JsonSchema\ValidationException` keep their legacy names.

### Check Modes and Formats

- Implemented: `CHECK_MODE_NORMAL`, `CHECK_MODE_COERCE_TYPES`, `CHECK_MODE_EXCEPTIONS`, `CHECK_MODE_DISABLE_FORMAT`.
- The other jsonrainbow-compatible `CHECK_MODE_*` constants are defined for compatibility but are not implemented; unsupported flags are ignored.
- Supported `format` values: `email`, `uri`, `uri-reference`, `date`, `time`, `date-time`, `ipv4`, `ipv6`, `hostname` (ASCII LDH labels), `uuid`. Unknown formats and unsupported IDN/IRI formats are treated as valid per JSON Schema.
- Plain PHP arrays cannot distinguish an empty JSON object from an empty JSON array; use `stdClass` schemas (`json_decode()` default) when that distinction matters (for example `items: {}` vs `items: []`).

## Error Format

Errors match jsonrainbow/json-schema format:

```php
[
    'property'   => 'user.email',     // Dot notation path
    'pointer'    => '/user/email',    // JSON Pointer
    'message'    => 'Type mismatch',
    'constraint' => 'type',           // Constraint name
    'context'    => 1                 // ERROR_DOCUMENT_VALIDATION
]
```

## Supported Keywords

| Category | Keywords |
|----------|----------|
| Type | `type` |
| String | `minLength`, `maxLength`, `pattern`, `format` |
| Number | `minimum`, `maximum`, `exclusiveMinimum`, `exclusiveMaximum`, `multipleOf` |
| Array | `items`, `additionalItems`, `minItems`, `maxItems`, `uniqueItems`, `contains` |
| Object | `properties`, `additionalProperties`, `required`, `minProperties`, `maxProperties`, `propertyNames`, `dependencies` |
| Combinators | `allOf`, `anyOf`, `oneOf`, `not` |
| Conditional | `if`, `then`, `else` |
| Reference | `$ref`, `definitions`, `$defs` |
| Other | `enum`, `const` |

## Support Status

| Area | Status |
|------|--------|
| Drafts | Draft-04, Draft-06, Draft-07 |
| Local `$ref` | JSON Pointer, empty pointer tokens, anchors / plain-name fragments |
| URI `$ref` | Relative URI, absolute URI, absolute-path reference, URN, dot-segment normalization |
| `$id` / `id` | Draft-aware base URI changes (`id` for Draft-04, `$id` for Draft-06/07) |
| Recursive schemas | Supported with validation depth protection |
| Remote `$ref` | Supported through PHP resolver callback; no HTTP client is built into the extension |
| Official Test Suite | 2365/2365 passing (array and `stdClass` schemas), 0 skipped for Draft-04/06/07 |

## Quality Assurance

This extension was implemented with [Claude Code](https://claude.ai/code) (Opus 4.5) and undergoes rigorous testing:

| Test | Coverage |
|------|----------|
| **JSON Schema Test Suite** | 2365/2365 tests passed with array and `stdClass` schemas (100%, 0 skipped) |
| **PHPT Unit Tests** | 29 tests covering all features, production-like scenarios and review regressions |
| **Shadow Validation** | 24 representative cases checked against jsonrainbow/json-schema (0 differences) |
| **Production Soak** | Repeated validation, 32 external documents, multi-tenant isolation, 1,000-property schemas, recursive data |
| **PHPUnit Tests** | 1371 tests including JSON Schema Test Suite and jsonrainbow compatibility |
| **Memory Leak Detection** | Valgrind + PHP's built-in leak detector |
| **Multi-version Testing** | PHP 8.1, 8.2, 8.3, 8.4, 8.5, 8.6 |

### Memory Safety

```bash
# Run with Valgrind memory check
USE_ZEND_ALLOC=0 ZEND_DONT_UNLOAD_MODULES=1 \
make test TESTS=tests/ TEST_PHP_ARGS="-m"

# Result (verified in Docker php:8.4-cli / Linux / Valgrind 3.24.0):
# 29/29 passed, Tests leaked: 0 (0.0%)
```

### Continuous Integration

All tests run automatically on every push via GitHub Actions, including:
- Compilation on multiple PHP versions
- Full test suite execution
- Memory leak detection with Valgrind

## License

MIT
