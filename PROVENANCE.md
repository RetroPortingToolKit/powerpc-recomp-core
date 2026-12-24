# Provenance

## Archived extraction candidate

Candidate: mstan/powerpc-recomp-core-candidate-20261124.
Root snapshot: b317d0e7b8288b2b644c0549e7286d3add25b436.

The candidate is fully absorbed or superseded as of ee1c07815921dbec8416ca206920bbb329f9f527.
The historical extraction qualification is retained in QUALIFICATION.md.
Current implementation and licence/provenance statements supersede the
candidate snapshot; existing licence grants and third-party notices are
unchanged.
EXTRACTION.md and UPSTREAM.md retain the fuller DolRecomp/ExpansionPak source
history. Candidate CPU/emitter code is superseded by the current implementation;
its GPL licence, attributes and contributor records are already present.

## Wii U module reader

`src/frontend/container/rpx_module.{c,h}` adapts the section mapping and
relocation rules of Cemu `src/Cafe/OS/RPL/rpl.cpp` at
2f49c079da1d50b85cea0ed99aedda58846b3523 (MPL-2.0). `tests/rpx_fixture.h` is a
synthetic module; it contains nothing from a real one.
