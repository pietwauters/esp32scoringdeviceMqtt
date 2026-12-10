# OpenPiste protocol specifications

The protocol specifications this firmware implements are **not kept in this
repository**. The only official versions live in the OpenPiste protocols repo:

**https://github.com/OpenPiste/protocols**

| Document | What it covers |
|----------|----------------|
| [`docs/level1.md`](https://github.com/OpenPiste/protocols/blob/main/docs/level1.md) | Level 1: EFP1.1 (Cyrano) payloads carried over MQTT |
| [`docs/level2.md`](https://github.com/OpenPiste/protocols/blob/main/docs/level2.md) | Level 2: OPP2, the native MQTT/JSON protocol |
| [`docs/level3.md`](https://github.com/OpenPiste/protocols/blob/main/docs/level3.md) | Level 3 |
| [`docs/mqtt-introduction.md`](https://github.com/OpenPiste/protocols/blob/main/docs/mqtt-introduction.md) | Introduction to MQTT for OpenPiste |
| [`docs/oprcp.md`](https://github.com/OpenPiste/protocols/blob/main/docs/oprcp.md) | OPRCP remote control protocol |
| [`schemas/`](https://github.com/OpenPiste/protocols/tree/main/schemas) | Machine-readable schemas |

Section numbers quoted in this repository's code comments and documents
(e.g. "level2.md §25.8") refer to the official documents above.

Earlier copies of `level1.md` and `level2.md` lived in this `docs/` folder.
They were removed on 2026-12-10 because they had drifted out of sync with the
official versions. They remain in this repository's git history.

To change a specification, open a pull request against
`OpenPiste/protocols`, not against this repository.

The Cyrano/EFP1.1 specification itself is not an OpenPiste document. A copy
is kept here as [`CyranoProtocol-1-1.pdf`](CyranoProtocol-1-1.pdf).
