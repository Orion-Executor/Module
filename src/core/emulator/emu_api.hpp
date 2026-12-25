#pragma once

// Control ABI between the emulator (RobloxPlayerBeta.dll) and the module
// (Module.dll). The emulator owns one static instance and hands the pointer to
// the module right after LoadLibraryW, so the module never resolves the
// emulator through the loader: stealth wipes the PE headers and the LDR entry,
// which makes GetModuleHandleW / GetProcAddress useless for it.
//
// The emulator build reads this header from module/src/core/emulator; keep the
// struct layout and the export name stable, both sides are compiled apart.

#include <cstdint>

namespace orion::emu_api
{

// Version 2 appends telemetry queries after the v1 Api prefix. The prefix
// layout is unchanged so a v1 consumer still reads valid leading fields.
inline constexpr uint32_t VERSION = 2;
inline constexpr const char* ATTACH_EXPORT = "orion_emu_attach";

// When a flag actually changes behaviour.
enum class Effect : int32_t
{
    Live = 0,       // takes effect the moment it is set
    NextAttach = 1, // stored now, applied when the client is launched again
};

// Return codes of Api::flag_set.
enum FlagResult : int32_t
{
    FLAG_LIVE = 1,
    FLAG_NEXT_ATTACH = 0,
    FLAG_UNKNOWN = -1,
    FLAG_REJECTED = -2,
};

struct FlagInfo
{
    const char* name;
    uint32_t mask;
    Effect effect;
    const char* note;
};

struct Telemetry
{
    uint32_t size;
    uint32_t schema;

    uint64_t uptime_ms;

    uint32_t det_total;
    uint32_t det_suspicious;
    uint32_t det_confirmed;
    uint32_t det_self_seen;
    uint32_t det_debug_checks;
    uint32_t det_mem_scans;
    uint32_t det_mod_enums;
    uint32_t det_thread_stack;
    uint32_t det_timing_probes;
    uint32_t det_hwid_reads;
    uint32_t det_svc_events;
    uint32_t det_heat;
    uint32_t det_events;
    uint32_t det_rate_drop;
    uint64_t det_last_rva;
    uint32_t det_last_source;
    uint32_t det_last_kind;
    uint32_t det_last_verdict;

    uint32_t resp_triggers;
    uint32_t resp_suspicious;
    uint32_t resp_confirmed;
    uint32_t integrity_checks;
    uint32_t integrity_mismatches;
    uint32_t integrity_repairs;
    uint32_t integrity_checks_failed;
    uint64_t resp_last_trigger_ms;
    uint64_t resp_boost_until_ms;

    uint32_t raw_scans;
    uint32_t raw_regions;
    uint32_t raw_stubs_found;
    uint32_t raw_stubs_patched;
    uint32_t raw_stubs_skipped;
    uint32_t raw_stubs_indirect;

    uint32_t nt_monitored;
    uint32_t nt_mismatches;
    uint32_t nt_thunk_bad;

    // Bit 0: response boost active. Bit 1: ntdll patches intact.
    uint32_t health_flags;

    uint32_t mod_trust_checks;
    uint32_t mod_trust_allowed;
    uint32_t mod_trust_rejected;
    uint32_t mod_trust_signed_valid;
    uint32_t mod_trust_unsigned;
    uint32_t mod_trust_invalid;
    uint32_t mod_trust_pin_matched;
    uint32_t mod_trust_signer_matched;

    uint32_t ldr_loads;
    uint32_t ldr_unloads;
    uint32_t ldr_matched_self;
    uint32_t ldr_hidden;
    uint32_t ldr_dropped;
    uint32_t tls_callbacks_ran;
    uint32_t tls_callbacks_skipped;

    uint32_t dr_sweeps;
    uint32_t dr_armed;
    uint32_t dr_verified;
    uint32_t dr_repaired;
    uint32_t dr_cleared;

    uint32_t peb_audit_checks;
    uint32_t peb_audit_relinked;
};

struct TelemetryEvent
{
    uint64_t tick;
    uint64_t caller;
    uint64_t a0;
    uint64_t a1;
    uint64_t a2;
    uint64_t a3;
    uint32_t tid;
    uint16_t kind;
    uint8_t source;
    uint8_t verdict;
    uint32_t seq;
    uint32_t pad;
};

struct Api
{
    uint32_t version;
    uint32_t flag_count;
    const FlagInfo* flags;

    // 1 or 0, FLAG_UNKNOWN when the name is not in flags.
    int (*flag_get)(const char* name);
    // FlagResult. Never throws, never blocks on the console thread.
    int (*flag_set)(const char* name, int value);

    uint32_t (*seed)(void);
    // -1 when the profile string is empty or longer than 255 bytes.
    int (*seed_set)(const char* profile);

    // open: 1 show, 0 hide, -1 query. Returns 1 open, 0 closed, -2 when the
    // console driver is unavailable.
    int (*console)(int open);

    // Snapshot of emu_status.txt as text. Returns bytes written, -1 on overflow
    // or when no snapshot can be produced.
    int (*status)(char* out, uint32_t cap);

    const char* build;
    const char* (*module_status)(void);

    // v2 appended telemetry queries. Returns 1 on success, 0 on invalid args.
    int (*telemetry)(Telemetry* out);
    // Copies up to cap recent events (oldest first); returns count copied.
    uint32_t (*recent_events)(TelemetryEvent* out, uint32_t cap);
    // Same ring with a source bitmask (0 = any) and exact kind (0xFFFFFFFF = any).
    uint32_t (*recent_events_filter)(uint32_t source_mask, uint32_t kind, TelemetryEvent* out, uint32_t cap);
};

static_assert(sizeof(TelemetryEvent) == 64);

using AttachFn = void (*)(const Api*);

} // namespace orion::emu_api
