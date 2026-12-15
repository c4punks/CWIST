// Command cwist-conformance drives a running CWIST conformance server
// (tests/conformance_server.c) over the wire with protocol cases ported from
// external test suites that CI cannot run as they are (they need .NET, a
// browser or a large Python stack). Each case names the RFC section it checks
// and the suite it came from.
//
// Usage:
//
//	cwist-conformance [-v] SUITE HOST:PORT
//
// SUITE is h1, ws, h2, h3 or h3wt. h1, ws and h2 speak cleartext TCP (h2
// uses prior knowledge); h3 and h3wt speak QUIC to the same port number over
// UDP and do not verify the server certificate. h3wt expects a server
// started with CONFORMANCE_H3_WT (a WebTransport handler, so extended
// CONNECT and HTTP datagrams are on).
//
// A case marked as an expected failure (xfail) records a known CWIST
// deviation with the reason. It does not fail the run while it keeps
// failing; if it starts to pass, the run fails so the marker gets removed.
package main

import (
	"flag"
	"fmt"
	"os"
	"sort"
	"strings"
	"time"
)

// Case is one conformance check.
type Case struct {
	ID     string // stable identifier, suite prefix + number
	Source string // the external suite and case the check was ported from
	RFC    string // "RFC 9112 section 6.3"
	Name   string // what is checked
	Run    func(target string) error
	// XFail, when set, is why CWIST is known to fail this case.
	XFail string
}

var suites = map[string][]Case{}

func register(suite string, cases ...Case) { suites[suite] = append(suites[suite], cases...) }

var verbose = flag.Bool("v", false, "print every case, not only failures")

func main() {
	flag.Usage = func() {
		fmt.Fprintf(os.Stderr, "usage: cwist-conformance [-v] SUITE HOST:PORT\nsuites:")
		names := make([]string, 0, len(suites))
		for n := range suites {
			names = append(names, n)
		}
		sort.Strings(names)
		fmt.Fprintf(os.Stderr, " %s\n", strings.Join(names, " "))
	}
	flag.Parse()
	if flag.NArg() != 2 {
		flag.Usage()
		os.Exit(2)
	}
	suite, target := flag.Arg(0), flag.Arg(1)
	cases, ok := suites[suite]
	if !ok {
		flag.Usage()
		os.Exit(2)
	}
	var failed, xfailed, xpassed int
	for _, c := range cases {
		start := time.Now()
		err := c.Run(target)
		took := time.Since(start).Round(time.Millisecond)
		switch {
		case err == nil && c.XFail == "":
			if *verbose {
				fmt.Printf("  ok    %s %s (%s)\n", c.ID, c.Name, took)
			}
		case err == nil:
			xpassed++
			fmt.Printf("  XPASS %s %s: passes now, remove the xfail marker (%s)\n", c.ID, c.Name, c.XFail)
		case c.XFail != "":
			xfailed++
			if *verbose {
				fmt.Printf("  xfail %s %s: %v (known: %s)\n", c.ID, c.Name, err, c.XFail)
			}
		default:
			failed++
			fmt.Printf("  FAIL  %s %s, %s [%s]: %v\n", c.ID, c.Name, c.RFC, c.Source, err)
		}
	}
	fmt.Printf("cwist-conformance %s: %d cases, %d failed, %d expected failures, %d unexpected passes\n",
		suite, len(cases), failed, xfailed, xpassed)
	if failed > 0 || xpassed > 0 {
		os.Exit(1)
	}
}
