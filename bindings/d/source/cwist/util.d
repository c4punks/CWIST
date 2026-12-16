/**
 * Small utilities: SipHash, the core log, memory pressure, and the
 * full-GC switches an application calls.
 */
module cwist.util;

import cwist.base;
import cwist.c;

/// SipHash-2-4 of `data` under a 16 byte key.
ulong sipHash24(scope const(void)[] data, ref const ubyte[16] key) @trusted
{
    return siphash24(data.ptr, data.length, key.ptr);
}

/// A random SipHash key.
ubyte[16] hashSeed() @trusted
{
    ubyte[16] key;
    cwist_generate_hash_seed(key.ptr);
    return key;
}

/// Levels of the core log (`cwist_macro_log_level_t`); `Logger` in `cwist.ops` is the structured logger.
enum CoreLogLevel : cwist_macro_log_level_t
{
    none = CWIST_LOG_LEVEL_NONE,
    debug_ = CWIST_LOG_LEVEL_DEBUG,
    info = CWIST_LOG_LEVEL_INFO,
    warn = CWIST_LOG_LEVEL_WARN,
    error = CWIST_LOG_LEVEL_ERROR,
}

/// Sets the core log level from the CWIST_LOG_LEVEL environment variable (none, debug, info, warn, error).
void coreLogInit() @trusted
{
    cwist_log_init();
}

/// The process-wide core log level. Not synchronised: set it at startup.
CoreLogLevel coreLogLevel() @trusted
{
    return cast(CoreLogLevel) g_cwist_log_level;
}

/// ditto
void coreLogLevel(CoreLogLevel level) @trusted
{
    g_cwist_log_level = level;
}

/**
 * Writes one line to the core log (stderr) when `level` is at or above the
 * current level and logging is not off, as the C `CWIST_LOG` macro does.
 */
void coreLog(CoreLogLevel level, scope const(char)[] message) @trusted
{
    const current = g_cwist_log_level;
    if (level >= current && current > CWIST_LOG_LEVEL_NONE)
        cwist_log_write(level, "%s", cz(message));
}

/// Available system memory in bytes (within the cgroup limit on Linux); 0 when unknown.
ulong availableRam() @trusted
{
    return cwist_get_available_ram();
}

/// True when less than `thresholdBytes` of memory is available.
bool ramCritical(ulong thresholdBytes) @trusted
{
    return cwist_is_ram_critical(thresholdBytes);
}

/**
 * Turns full-GC mode on or off for the process. Only the first call counts:
 * make it at startup, before threads exist. Later calls do nothing.
 */
void fullGc(bool enable) @trusted
{
    cwist_full_gc(enable);
}

/// True when full-GC mode is on.
bool fullGcEnabled() @trusted
{
    return cwist_full_gc_enabled();
}

/// True once `fullGc` was called (the setting can no longer change).
bool fullGcLocked() @trusted
{
    return cwist_full_gc_locked();
}

/**
 * Retires every CWIST allocation the calling thread still tracks (full-GC
 * mode). Call it only where the thread holds no CWIST memory it will touch
 * again, such as the end of a self-contained job.
 */
void gcScopeFlush() @system
{
    cwist_gc_scope_flush();
}

/// Number of allocations the calling thread tracks for its sweep.
size_t gcScopePendingCount() @trusted
{
    return cwist_gc_scope_pending_count();
}

/// Runs deferred frees that are now safe; call it periodically from one place.
void gcPipelineTick() @trusted
{
    cwist_gc_pipeline_tick();
}

unittest
{
    ubyte[16] key;
    foreach (i, ref b; key)
        b = cast(ubyte) i;
    // Reference vector of SipHash-2-4 for the empty input under key 00..0f.
    assert(sipHash24(null, key) == 0x726fdb47dd0e0e31UL);
    assert(sipHash24("abc", key) == sipHash24(cast(const(ubyte)[])[0x61, 0x62, 0x63], key));
    assert(sipHash24("abc", key) != sipHash24("abd", key));
    auto a = hashSeed(), b = hashSeed();
    assert(a != b);

    const before = coreLogLevel;
    coreLogLevel = CoreLogLevel.error;
    assert(coreLogLevel == CoreLogLevel.error);
    coreLog(CoreLogLevel.info, "suppressed");
    coreLogLevel = CoreLogLevel.none;
    coreLog(CoreLogLevel.error, "also suppressed");
    assert(throws({ coreLogLevel = CoreLogLevel.debug_; coreLog(CoreLogLevel.error, "a\0b"); }));
    coreLogLevel = before;
    coreLogInit();
    coreLogLevel = before;

    assert(availableRam() > 0);
    assert(!ramCritical(1) && ramCritical(ulong.max));

    // Reading the switches does not latch them.
    const locked = fullGcLocked();
    const enabled = fullGcEnabled();
    assert(fullGcLocked() == locked && fullGcEnabled() == enabled);
    assert(gcScopePendingCount() >= 0);
    gcPipelineTick();
}
