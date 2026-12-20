<?php

declare(strict_types=1);

namespace JsonSchema;

use JsonSchema\Constraints\BaseConstraint;
use JsonSchema\Constraints\Constraint;

/**
 * PECL-accelerated JSON Schema Validator (Adapter)
 *
 * This class extends the jsonrainbow/json-schema BaseConstraint to provide
 * full API compatibility while using the PECL extension for validation.
 *
 * @see https://github.com/jsonrainbow/json-schema
 */
class ValidatorAdapter extends BaseConstraint
{
    public const ERROR_NONE = 0x00000000;
    public const ERROR_ALL = 0xFFFFFFFF;
    public const ERROR_DOCUMENT_VALIDATION = 0x00000001;
    public const ERROR_SCHEMA_VALIDATION = 0x00000002;

    public const SCHEMA_MEDIA_TYPE = 'application/schema+json';

    /**
     * @var bool Whether the PECL extension is available
     */
    private bool $peclAvailable;

    /**
     * Constructor
     *
     * @param mixed $factory Factory instance for constraint creation
     */
    public function __construct($factory = null)
    {
        parent::__construct($factory);
        $this->peclAvailable = extension_loaded('json_schema');
    }

    private const NATIVE_SUPPORTED_MODES =
        Constraint::CHECK_MODE_NORMAL
        | Constraint::CHECK_MODE_DISABLE_FORMAT;

    /**
     * Validates the given data against the schema
     *
     * @param mixed    $value     The value to validate (passed by reference for coercion)
     * @param mixed    $schema    The schema to validate against
     * @param int|null $checkMode Validation mode flags
     *
     * @return int Error mask
     */
    public function validate(&$value, $schema = null, ?int $checkMode = null): int
    {
        $this->reset();

        if ($schema === null) {
            return self::ERROR_NONE;
        }

        $mode = $checkMode ?? Constraint::CHECK_MODE_NORMAL;

        // Use the native extension for non-mutating check modes; delegate mutating/pure-PHP-only
        // modes (coercion writeback, defaults, schema validation, jsonrainbow exceptions) to jsonrainbow/json-schema.
        if ($this->peclAvailable && ($mode & ~self::NATIVE_SUPPORTED_MODES) === 0) {
            return $this->validateWithPecl($value, $schema, $mode);
        }

        return $this->validateWithPurePhp($value, $schema, $checkMode);
    }

    /**
     * Validate using the native json_schema extension
     */
    private function validateWithPecl(&$value, $schema, int $checkMode): int
    {
        $result = \json_schema_validate_with_errors($value, $schema, $checkMode);

        if (!$result['valid']) {
            foreach ($result['errors'] as $error) {
                $this->addErrorFromPecl($error);
            }

            return self::ERROR_DOCUMENT_VALIDATION;
        }

        return self::ERROR_NONE;
    }

    /**
     * Fallback to pure PHP jsonrainbow/json-schema validator
     */
    private function validateWithPurePhp(&$value, $schema, ?int $checkMode): int
    {
        $validator = new Validator($this->factory);
        $errorMask = $validator->validate($value, $schema, $checkMode);
        $this->addErrors($validator->getErrors());

        return $errorMask;
    }

    /**
     * Add error from PECL extension format to BaseConstraint format
     */
    private function addErrorFromPecl(array $error): void
    {
        $this->addErrors([[
            'property' => $error['property'] ?? '',
            'pointer' => $error['pointer'] ?? '',
            'message' => $error['message'] ?? 'Validation error',
            'constraint' => $error['constraint'] ?? '',
            'context' => self::ERROR_DOCUMENT_VALIDATION,
        ]]);
    }

    /**
     * Check if the PECL extension is being used
     *
     * @return bool
     */
    public function isPeclAccelerated(): bool
    {
        return $this->peclAvailable;
    }

    /**
     * @deprecated Use validate() instead
     */
    public function check(&$value, $schema): int
    {
        return $this->validate($value, $schema);
    }

    /**
     * @deprecated Use validate() with CHECK_MODE_COERCE_TYPES instead
     */
    public function coerce(&$value, $schema): int
    {
        return $this->validate($value, $schema, Constraint::CHECK_MODE_COERCE_TYPES);
    }
}
