#pragma once

#include <cstdint>
#include <string>

namespace BuildIdentity
{
enum class TrustStatus
{
    Official,
    Unsigned,
    Tampered,
    Degraded,
};

const char* StatusName(TrustStatus status);

// Verifies the split watermark invariants generated into the binary.
void Initialize();

// True when the watermark parts still agree with the generated checksum and
// brand tag. Altered watermark data makes this false.
bool IsIntact();

TrustStatus Status();
bool IsOfficial();
bool IsTrusted();

// Updates the trust state from the release signature verifier. Degraded and
// Tampered states cannot be upgraded back to Official.
void SetSignatureStatus(TrustStatus status);

const std::string& BuildId();
const std::string& Commit();
const std::string& BrandId();

// "<version>+<build_id>"; used by identifyexecutor/getexecutorversion and
// MCP metadata so a resold binary still carries its build identity.
std::string VersionWithBuild();

// Derived from watermark slices; used by the MCP token and protocol metadata.
uint32_t ProtocolSalt();

// Machine-readable summary: "build=... commit=... trust=...".
std::string Details();
} // namespace BuildIdentity
