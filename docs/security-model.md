# Security Model

This document records the security boundary of the current Parsec implementation. It is not a proof or an audit.

## Parties and trust assumptions

Parsec runs with three logical ranks:

- Rank 0 and rank 1 are the MPC servers.
- Rank 2 is the client and input data holder.
- The client secret-shares inputs between the two servers.
- Results are reconstructed only to the designated client by the intended API flow.

The current design assumes the two MPC servers do not collude. It is intended for a semi-honest research setting:
parties are expected to follow the protocol while they may attempt to infer information from their local view. The
implementation does not currently claim malicious security, Byzantine fault tolerance, or protection when the two
servers combine their shares.

## Scope

The repository includes Boolean and arithmetic sharing, oblivious transfer, BMT generation, share conversion, secure
operators, and secure relational database operators. Security depends on using compatible primitives, non-overlapping
message tags for concurrent operations, suitable randomness, and the documented party roles.

The MPI and TCP backends transport protocol messages; they should not be treated as encrypted network channels by
default. Deployments must provide appropriate host, network, process, and transport protection.

The TCP backend can protect the link between the two servers (`--tcp_secure=auth|aead`, see the README): a per-run
X25519 key exchange authenticated with a pre-shared identity key, then AES-128-GCM per message with a sequence number
as nonce (`auth`: integrity only; `aead`: integrity and confidentiality), which rejects altered, replayed, reordered
and dropped messages. It authenticates the servers to each other only through that shared symmetric key, has no key
rotation within a run beyond the per-run keys, and does not cover the client's links or the MPI backend.

## Randomness

Shares, masks, BMT inputs, OT messages and choice bits are drawn from OpenSSL's CSPRNG (`RAND_bytes`) through
`Math::randBits()`, which is uniform over all 64-bit values, and `Math::randInt(lo, hi)`, which samples without modulo
bias. `Math::randInt()` without arguments returns only non-negative values and is meant for generating plaintext test
data, not for protocol randomness.

Base OTs use the Chou-Orlandi "simplest OT" protocol over NIST P-256 (about 128-bit security). The sender draws a fresh
key pair on every execution, received points are checked to lie on the curve and not to be the point at infinity, and
the OT keys are derived with domain-separated SHA-256 over the OT index, both public points and the shared point. The
construction is secure against semi-honest parties under the computational Diffie-Hellman assumption in the random
oracle model.

The IKNP OT extension between the servers transfers 128-bit seeds through 128 such base OTs per direction and expands
each seed with AES-128 keyed by that seed. The IKNP receiver picks a fresh 128-bit nonce for every execution, so PRG
output is never reused, and the IKNP sender's choice bits never leave the sender. The OT output hash is the tweakable
correlation-robust hash `H(i, x) = pi(pi(x) XOR i) XOR pi(x)` from Guo et al. (IEEE S&P 2020), where `pi` is fixed-key
AES-128 and the tweak `i` is the OT index; MP-SPDZ and EMP use the same construction.

`RandOtOperator` and `RandOtBatchOperator` are not secure: they mask every transfer with one random OT prepared at
start-up, so the receiver can learn unchosen messages. They remain only for benchmarks, log a warning when used, and no
protocol operator calls them.

## Observable information

Depending on the selected operator and application flow, parties or the surrounding system may observe metadata such
as message sizes, batch sizes, timing, operation order, table dimensions, process placement, and failure behavior.
Parsec does not currently claim to hide all access patterns or traffic analysis information.

Compaction (`View::clearInvalidEntries`, used by filters, joins and aggregations unless `--no_compaction=true` or
`--baseline_mode=true`) opens the bit length of the number of valid rows and truncates the view to the smallest
power-of-two prefix that holds them. The servers therefore learn the result size up to a factor of two, never the exact
count; an earlier "precise compaction" mode that opened the exact count has been removed.

Application code can also disclose values by reconstructing them to the wrong rank or by logging them. Review calls
to reconstruction APIs and logging paths as part of every security-sensitive change.

## Out of scope for current claims

- Collusion between the two MPC servers.
- Malicious parties that deviate from the protocol.
- Side-channel resistance, including timing, cache, speculative-execution, and memory-access side channels.
- Compromised hosts, compilers, dependencies, operating systems, or random-number sources.
- Denial of service and guaranteed secure erasure.
- Production-grade key management, authentication, authorization, or audit logging.

## Before a production deployment

A production deployment requires a protocol review against the application threat model, independent code audit,
dependency and supply-chain review, authenticated and protected transport, hardened randomness and secret handling,
side-channel analysis, operational monitoring, and an incident-response process.

If code behavior disagrees with this document, treat the discrepancy as a security issue and follow
[SECURITY.md](../SECURITY.md).
