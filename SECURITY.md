# Security Policy

## Supported Versions

| Version | Supported |
|---|---|
| `1.7.x` | Yes |
| `< 1.7.0` | Upgrade to latest `1.7.x` |

## Threat Model & Safety Commitments

Modern SQLite treats the following as security-relevant **P0 defects**:

- **Memory safety & undefined behavior** (buffer overflow, use-after-free, double-free,
  integer overflow UB, data races, leaks) when parsing or executing untrusted SQL or
  opening malformed/adversarial `.db`, `-wal`, `-shm`, `-journal`, FTS5 shadow-table,
  or JSON/JSONB inputs.
- **Durability & transaction atomicity bugs** (silent corruption, lost committed
  transactions under power loss / hard process kill, WAL snapshot corruption).
- **Authorizer / limit bypasses** (`sqlite3_set_authorizer`, `sqlite3_limit`,
  `sqlite3_enable_load_extension` disabled-by-default enforcement).

Note: Dynamic C extension loading (`sqlite3_load_extension`) executes native shared-library
code by design and is disabled by default until explicitly opted into via
`sqlite3_enable_load_extension(db, 1)`.

## Reporting a Vulnerability

Please do **not** open a public GitHub issue for suspected security vulnerabilities.

1. Use GitHub's private **Security Advisories** ("Report a vulnerability") on
   `algorithm-apprentice/modern-sqlite`.
2. Include a minimal SQL reproducer, malformed database/WAL/JSONB input (base64 or hex),
   target OS/compiler, and sanitizer stack trace if available.
3. We aim to acknowledge reports within 72 hours and deliver a verified fix with
   regression tests and sanitizer/fuzzer coverage.
