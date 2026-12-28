# Public Suffix List

`public_suffix_list.dat` is the unmodified list from
https://publicsuffix.org/list/public_suffix_list.dat, version
`2026-11-06_09-01-47_UTC`, upstream commit
`94ec5df7273926560d91e77c002000ba1a53fec4`. It includes both ICANN and private
domains and retains its MPL-2.0 license notice.

SHA-256 `027fe126522e646b2335c3d564750d7223f0994a1a460107ce4f3a40bd682310`.

`rules.inc` is the list's 10,406 rules, sorted and in ASCII, as the browser's
cookie policy compiles them in. `generate.py` converts Unicode labels with
Python's idna 3.11, by nontransitional UTS #46 and STD3 rules. Builds need
neither that package nor the network: update the list and run it by hand.

The matcher handles exact rules, wildcard rules, exceptions and unknown TLDs.
SOS2 additionally treats its reserved `sos2.local` namespace as a public suffix,
so one local page cannot set a parent-domain cookie for its neighbors.
