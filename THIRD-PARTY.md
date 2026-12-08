# Third-party code and credits

This firmware is a fork of [TinyDesk](https://github.com/tinydesk-project/tinydesk),
which is MIT. The fork is distributed under **GPL-3.0** (see `LICENSE`) because it
links [microLXMF](#the-tree) and wolfSSL, both GPL-3.0-compatible copyleft
libraries — a work that links them must be distributed under the GPL as a whole.
The upstream MIT notice is preserved verbatim in `LICENSE-MIT`, because MIT
requires that notice to travel with the code it covers.

Nothing here is this project's own work. Every entry below names the author to
credit and the licence it arrives under. If you believe an attribution is wrong
or missing, that is a bug — please report it.

## The tree

| Path | Project | Author / copyright | Licence |
|---|---|---|---|
| — | **TinyDesk** (upstream, this fork's base) | The TinyDesk Authors | MIT (`LICENSE-MIT`) |
| `third_party/tdsh` | **TinyDesk Shell** (`tdsh`) submodule | The TinyDesk Authors | MIT |
| `third_party/microReticulum` | **microReticulum** 0.5.0 — C++ Reticulum port | Chad Attermann | Apache-2.0 |
| `third_party/microLXMF` | **microLXMF** — LXMF messaging on microReticulum | Torlando Tech LLC (Chad Attermann) | **GPL-3.0-only** |
| `third_party/MsgPack-vendored` | **MsgPack** 0.4.2 | hideakitai | MIT |
| `third_party/arduino/ArduinoJson` | **ArduinoJson** | Benoit Blanchon | MIT |
| `third_party/arduino/ArxContainer` | **ArxContainer** | hideakitai | MIT |
| `third_party/arduino/ArxTypeTraits` | **ArxTypeTraits** | hideakitai | MIT |
| `third_party/arduino/Crypto` | **Crypto** — Arduino crypto library | Rhys Weatherley; 2024 fork by Chad Attermann | MIT |
| `third_party/arduino/DebugLog` | **DebugLog** | hideakitai | MIT |
| `third_party/arduino/microStore` | **microStore** | Chad Attermann | Apache-2.0 |
| `ports/twatchultra/components/micro-flac` | **micro-flac** 0.3.0 — FLAC codec | Kevin Ahrendt | Apache-2.0 |
| `ports/twatchultra/managed_components/wolfssl__wolfssl` | **wolfSSL / wolfCrypt** | wolfSSL Inc. | GPLv3-or-later, or commercial |
| `third_party/tdsh/third_party/wolfssh` | **wolfSSH** — SSH/SFTP server | wolfSSL Inc. | GPLv3-or-later, or commercial |
| `third_party/tdsh/third_party/micropython` | **MicroPython** (`py` command) | Damien P. George and contributors | MIT |
| `ports/twatchultra/components/nofrendo` | **nofrendo** — NES emulator (slot B) | retro-go fork of the original | GPL-2.0 (see note) |
| `ports/twatchultra/components/gnuboy` | **gnuboy** — Game Boy emulator (slot B) | laguna; retro-go fork | GPL-2.0 (see note) |
| `ports/twatchultra/components/pokemini` | **PokeMini** — Pokémon Mini emulator (slot B) | JustBurn | GPL-3.0-or-later |

Each vendored tree keeps its own `LICENSE` / `COPYING` file. Where a vendored
copy carries a local patch, the patch is noted below.

## Local modifications to vendored code

These are the only edits made to third-party sources, kept minimal so the trees
stay updatable from upstream.

- **MsgPack 0.4.2** — `Packer::packRawBytes` (both overloads) and
  `Unpacker::indices` made public. microLXMF uses both, and 0.4.2 keeps them
  private. Upstream's CI only builds that path for native targets, so the
  Arduino/ESP32 path fails against a stock copy.
- **microReticulum — single-task re-entrancy and deferred channel retries.**
  Two changes that only matter because this port runs Reticulum on one FreeRTOS
  task and dispatches receipt timeouts synchronously, where the MIT reference
  runs jobs on one thread and dispatches timeouts on another. **Files added**:
  `DiagStages.h`, RAM-only landmark counters read through the port's `rns`
  command, because a wedged node task writes nothing to any log. **Files
  modified**: `Transport.{h,cpp}` (`_jobs_depth`, so `outbound()`/`inbound()`
  cannot wait for a `_jobs_running` flag that its own caller holds — that
  self-deadlock was measured at 33,808 spins), `Channel.{h,cpp}`
  (`service_retries()`; a timeout is recorded and serviced from the owner's
  loop instead of resending inside `Transport::jobs()`, which kept the receipt
  cull loop above its cap indefinitely), plus the stage marks in
  `Reticulum.cpp` and `Packet.cpp`. See core-log entry 47.

- **microReticulum — Link/outlet reference cycle broken.** `LinkData` owns
  its `LinkChannelOutlet` through a `shared_ptr`, and the outlet held the
  `Link` by value; a `Link` is a `shared_ptr` onto the `LinkData` it came from,
  so `LinkData -> outlet -> Link -> LinkData` could never be freed by reference
  counting. Every accepted connection leaked its link, its Channel and all
  their buffers, and nothing was reclaimed at idle. Measured on this board:
  six connections, six `LinkData` created, none destroyed. **File modified**:
  `Link.cpp` resets the outlet at `link_closed()`, after `Channel::shutdown()`
  has cleared the Channel's pointer to it. See core-log entry 49.

- **microLXMF — null-identity guard in signature validation.** `validate_signature()`
  tested `!_source` to decide whether to recall the sender's identity, but a
  `Destination` rebuilt from a hash is non-null and carries no identity, so the
  recall was skipped and the `validate()` below dereferenced a null identity and
  aborted. Measured on the T-Watch Ultra: an LXMF message from a peer whose
  identity was not cached took the board down with
  `assert failed: RNS::Identity::validate(...) Identity.cpp:573 (_object)`.
  Any peer could trigger it by sending without announcing first -- a denial of
  service needing no credentials, only the address. The guard now tests
  `!_source || !_source.identity()`. **File modified**: `LXMessage.cpp`. See
  core-log entry 51.

- **TinyDesk Shell (`third_party/tdsh`) — SSH/SFTP compiled out, this port
  only.** The T-Watch Ultra retired its SSH server on 2026-12-07 (core-log
  entry 40): wolfSSH's server task needs one contiguous 18,432-byte internal
  block and the Reticulum node, which is always on because it also carries
  LXMF, leaves the largest block at 11,264, so the two cannot coexist on this
  board. Files **added**: `ports/esp_idf/components/tdsh/src/tdsh_ssh_absent.c`,
  which supplies the four SSH symbols other files reference (`terminal_columns`,
  `break_requested`, `is_running`, `set_running`) with "not available" answers.
  Files **modified**: the component's `CMakeLists.txt` (`src/tdsh_ssh.c`
  replaced by the stub, `wolfssh_local` dropped from `REQUIRES`, the
  `WOLFSSH_SFTP` define removed) and `src/tdsh_commands_espidf.c` plus
  `src/tdsh_espidf_internal.h` (the `ssh` command row and its declaration
  removed). `src/tdsh_ssh.c` itself is untouched and still in the tree. This
  is a port decision, not an upstream one: a board that wants SSH keeps the
  original source in the component list. Saves 159,760 bytes of image, and
  wolfSSH and wolfSSL contribute no linked objects.

- **microReticulum** — no source change for the UDP interface. The UDP
  interface is compiled with `ARDUINO` undefined so it takes its POSIX socket
  path, and the Arduino identifiers it still needs are supplied by
  `ports/twatchultra/components/rns/shim/arduino_shim.h` rather than by editing
  the library.
- **microReticulum — Channel implemented** (this fork's work, not upstream's).
  Upstream declares `Channel` and never implements it: `Channel.h` was an empty
  shell, `Link::get_channel()` and the `CHANNEL` case in `Link::receive()` were
  commented out. Files **added**: `Channel.{h,cpp}` and
  `LinkChannelOutlet.{h,cpp}`, ported from the MIT Python reference
  `RNS/Channel.py`. Files **modified**: `Link.{h,cpp}` (`get_channel()`, the
  `CHANNEL` receive case with its decryption and proof), `LinkData.h` (outlet
  ownership), `Packet.{h,cpp}`. Three of those modifications repair defects that
  would otherwise make Channel silently unreliable; each is commented at its
  site and listed here because they change behaviour outside `Channel`:
  - `PacketReceipt::validate_link_proof` had `if (false)` where the reference
    calls `link.validate(signature, hash)`. Every link packet receipt therefore
    stayed `SENT` for ever. Channel's reliability is built on those receipts, so
    without this every channel message would be retransmitted until the retry
    budget expired and the link was torn down.
  - `PacketReceipt::set_timeout` took `int16_t`; the reference's Channel backoff
    is fractional (as low as 0.025 s), so timeouts truncated to zero and fired
    immediately. Widened to `double`. Existing callers pass whole seconds and
    are unaffected.
  - `Destination` defaults to `PROVE_NONE`; the watch's destination now sets
    `PROVE_ALL` so ordinary link data is proved too. Incoming `CHANNEL` packets
    are proved directly by `Link::receive`, which is what the reference does.
- **microReticulum — empty aspects held absent.** `Destination`'s five-argument
  constructor built its aspects string unconditionally, so a caller passing an
  empty string produced the name `rnsh.` rather than `rnsh`, and the destination
  hash therefore never matched the address a reference peer derives. The
  constructor now keeps a null `aspects` null through the three calls that
  already handle it (`expand_name`, `hash`, `name_hash`) and only builds a
  string for the identity-suffix branch. Required by the rnsh shell, whose app
  name has no aspects.
- **gnuboy, nofrendo, micro-flac** — vendored unmodified.

## The Reticulum protocol

Reticulum is created by **Mark Qvist** and the Python reference implementation
(<https://github.com/markqvist/Reticulum>) is **MIT**-licensed. microReticulum
(Apache-2.0) and microLXMF (GPL-3.0-only) are independent ports by Chad
Attermann. Where this project needs to understand wire behaviour, the MIT Python
reference is the normative source.

## Design references, not code

**Leviculum** (<https://codeberg.org/Lew_Palm/Leviculum>, AGPL-3.0-or-later) is an
independent Rust implementation of Reticulum, and a useful reference for how the
protocol behaves — particularly for the `Channel` subsystem that microReticulum
declares but does not implement. **No Leviculum code is copied into this
repository.** AGPL-3.0 is not compatible with combining into this tree's
GPL-3.0 firmware, and its network clause would reach further than this project
intends. Its behaviour may inform a port written from the MIT Python reference;
its expression may not.

## Fonts

- `apps/pyui_font.c` uses glyphs of **Uni2-VGA16** by Dmitry Bolkhovityanov (MIT).
- `ports/crowpanel7` uses **Terminus Font** by Dimitar Toshkov Zhekov
  (SIL Open Font License 1.1), in `ports/crowpanel7/main/OFL-Terminus.txt`.

## Open licence question — slot B

`gnuboy` and `nofrendo` ship a stock GPL-2.0 `COPYING` with no per-file grant and
no statement of "or any later version" in their sources or READMEs. Read
strictly, that is **GPL-2.0-only**, which cannot be combined into a GPL-3.0 work.
Slot B links them alongside microLXMF (GPL-3.0-only), so that image's licence
position is unresolved rather than settled.

This is pre-existing, not introduced by the move to GPL-3.0, and it is recorded
here rather than glossed over. Resolving it needs one of: confirmation from
upstream that the grant is GPL-2.0-or-later, a replacement core under a
compatible licence, or slot B distributed separately under terms that satisfy
both. Until one of those happens, treat the slot B image as unresolved.
