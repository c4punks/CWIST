/**
 * Compile-time API coverage check: every function of the C API baseline
 * (docs/api/v4.0-api-baseline.txt) must exist in the ImportC module
 * `cwist.c`, unless ../api-unbound.txt lists it. A listed function that does
 * exist fails too, so the list can only shrink. This catches declarations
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

private enum baselineText = import("v4.0-api-baseline.txt");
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
    static if (listed(name))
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
        if (!listed(name))
            n++;
    return n;
}();
