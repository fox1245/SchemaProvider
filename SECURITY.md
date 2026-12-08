# Security Policy

SchemaProvider is a personal, pre-1.0 (`0.4.x` alpha) open-source project maintained on a strictly voluntary, **best-effort** basis with **no warranty, no service-level agreement (SLA), and no obligation to provide updates, patches, or security responses**.

## Supported Versions

No version carries a support guarantee, maintenance window, or backport commitment. Any fixes that are made land on `main` first.

| Version | Status |
| ------- | ------ |
| `main` | Best-effort only (no guarantee or timeline) |
| Latest `0.4.x` release | No backport commitment; upgrade to latest if/when released |
| Older releases (`<` latest `0.4.x`) | Unsupported / unmaintained |

## No SLA or Patch Commitment

- There is **no guaranteed acknowledgement time, triage window, fix deadline, or disclosure schedule**.
- Vulnerability reports may be deferred indefinitely, declined, or closed without a fix at the maintainer's sole discretion.
- Maintenance of this repository may be paused or discontinued at any time without notice.
- There is **no bug bounty program** or financial reward for reports.

## Reporting a Vulnerability

If you believe you have found a security issue in SchemaProvider's own source code, please avoid posting live exploits publicly and report it privately via GitHub's private vulnerability reporting:

- <https://github.com/fox1245/SchemaProvider/security/advisories/new>

Please include, if available:
- affected version or commit SHA;
- affected component or wire family;
- minimal reproduction steps and observed impact.

**Do not** include real API keys, tokens, credentials, archive encryption keys, or personal data in any report.

## Scope and Third-Party Dependencies

- **In scope (best-effort review only):** SchemaProvider source code maintained directly in this repository when a vulnerability is reachable through SchemaProvider itself.
- **Out of scope:** vulnerabilities in external, optional, system, or transitive dependencies (such as `libcurl`, OpenSSL/TLS libraries, compression libraries, `nghttp2`, `libsodium`, OS packages, compilers, or CI runners), upstream API providers, or host applications integrating this SDK. Please report dependency issues to their respective upstream projects.
- Users and redistributors are **solely responsible** for auditing, pinning, patching, rebuilding, and monitoring CVEs in their own environments and in any binaries or packages they link or distribute.

## Disclaimer

This software is provided **"AS IS"**, without warranty of any kind, and all risk of use rests solely with the user. See [LICENSE](LICENSE) (MIT License) and [Disclaimer and Limitation of Liability](README.md#disclaimer-and-limitation-of-liability). Third-party license notices are recorded in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Nothing in this policy creates a contractual obligation, warranty, or legal/compliance guarantee.
