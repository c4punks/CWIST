/**
 * Compile-time API coverage check: every function of the C API baseline
 * (docs/api/v4.0-api-baseline.txt) must exist in the ImportC module
 * `cwist.c`, unless ../api-unbound.txt lists it. A listed function that does
 * exist fails too, so the list can only shrink. Functions that
 * ../../platform-only.txt marks as declared on one OS only must exist on that
 * OS and be absent on the others. This catches declarations
 * ImportC drops, which the toolchain-free scripts/ci/check_binding_coverage.py
 * cannot see.
 */
module coverage;

import cwist.c;

private string[] section(string text, string name)
{
    import std.algorithm : startsWith;
    import std.string : lineSplitter, strip;

    string[] out_;
    bool inside;
    foreach (line; text.lineSplitter)
    {
        if (line.startsWith("== "))
        {
            inside = line.startsWith("== " ~ name ~ " (");
            continue;
        }
        auto l = line.strip;
        if (inside && l.length && !l.startsWith("#"))
            out_ ~= l;
    }
    return out_;
}

private string[] unbound(string text)
{
    import std.string : indexOf, lineSplitter, strip;

    string[] out_;
    foreach (line; text.lineSplitter)
    {
        auto hash = line.indexOf('#');
        auto l = (hash < 0 ? line : line[0 .. hash]).strip;
        if (!l.length)
            continue;
        auto colon = l.indexOf(':');
        out_ ~= (colon < 0 ? l : l[0 .. colon]).strip;
    }
    return out_;
}

/// `name  os  # reason` lines of platform-only.txt, as [name, os] pairs.
private string[2][] platformOnly(string text)
{
    import std.array : split;
    import std.string : indexOf, lineSplitter, strip;

    string[2][] out_;
    foreach (line; text.lineSplitter)
    {
        auto hash = line.indexOf('#');
        auto fields = (hash < 0 ? line : line[0 .. hash]).strip.split;
        if (fields.length == 2)
            out_ ~= [fields[0], fields[1]];
    }
    return out_;
}

version (linux)
    private enum hostOs = "linux";
else version (OSX)
    private enum hostOs = "macos";
else
    private enum hostOs = "other";

private enum baselineText = import("v4.0-api-baseline.txt");
private enum platformNames = platformOnly(import("platform-only.txt"));

/// The OS a platform-only function belongs to, or null.
private string onlyOn(string name)
{
    foreach (p; platformNames)
        if (p[0] == name)
            return p[1];
    return null;
}
private enum unboundNames = unbound(import("api-unbound.txt"));
private enum functions = section(baselineText, "functions") ~ section(baselineText, "experimental functions");

private bool listed(string name)
{
    foreach (u; unboundNames)
        if (u == name)
            return true;
    return false;
}

static foreach (name; functions)
{
    static if (onlyOn(name) !is null && onlyOn(name) != hostOs)
        static assert(!__traits(hasMember, cwist.c, name),
                name ~ " is " ~ onlyOn(name) ~ "-only in bindings/platform-only.txt but declared on " ~ hostOs);
    else static if (listed(name))
        static assert(!__traits(hasMember, cwist.c, name),
                name ~ " is reachable now: remove it from bindings/d/api-unbound.txt");
    else
        static assert(__traits(hasMember, cwist.c, name),
                name ~ " is missing from the D binding (add its header to source/cwist/c.c)");
}

/// Number of baseline functions bound, for the test log.
enum boundCount = () {
    size_t n;
    foreach (name; functions)
        if (!listed(name) && (onlyOn(name) is null || onlyOn(name) == hostOs))
            n++;
    return n;
}();
