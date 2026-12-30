# Security Policy

## Supported Versions

| Version | Supported |
| ------- | --------- |
| 0.2.x   | Yes       |
| < 0.2   | No        |

## Reporting a Vulnerability

Please report security vulnerabilities privately using [GitHub Security Advisories](https://github.com/Rashid2G/whiskdb/security/advisories/new) on `Rashid2G/whiskdb`. Do not open public issues for suspected security vulnerabilities.

When reporting, include:
- A concise description of the issue and its potential impact.
- Steps to reproduce or a minimal proof of concept.
- Affected version/commit and relevant configuration details.

## Response Timeline

- **Acknowledgment:** within 72 hours of report submission.
- **Triage & initial assessment:** within 7 days.
- **Fix & disclosure:** coordinated with the reporter once a patch is ready.

## Scope

Security issues of particular interest include:
- **WASM sandbox:** escapes, resource limit bypasses (memory/fuel/execution timeout), or host-function safety bugs.
- **Wire protocol & server:** authentication bypasses, denial-of-service, memory corruption, or injection issues.
- **Storage engine:** WAL/checkpoint parsing crashes, path traversal, or data corruption reachable via untrusted input.
