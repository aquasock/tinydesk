# Patches to submodules

`third_party/tdsh` is a git submodule pointing at
`https://github.com/tinydesk-project/tinydesk-shell.git`, an upstream tree this
project consumes but does not own. Changes the T-Watch Ultra port needs there
cannot be pushed upstream, so they are kept here as patches and applied by hand.

`third_party/microReticulum` is **not** a submodule -- it is committed directly
in this fork, so its changes live in normal commits and are recorded in
`THIRD-PARTY.md` rather than here.

## 0001-compile-out-ssh.patch

Compiles the SSH/SFTP server out of the shell component, which is how this port
retired SSH on 2026-12-07 (core-log entry 40 in the Escapement repository).

**Why.** wolfSSH's server task needs one contiguous 18,432-byte block of
internal RAM. The Reticulum node always runs, because it also carries LXMF and
the remote shell, and with it the largest free internal block is 11,264. The two
cannot coexist on this board -- measured, not inferred: with the node stopped
the block is 21,504, with it running 11,264.

**What it does.** Replaces `src/tdsh_ssh.c` in the component's source list with
`src/tdsh_ssh_absent.c`, which answers the four SSH symbols other files
reference with "not available"; drops `wolfssh_local` from `REQUIRES` and the
`WOLFSSH_SFTP` define; and removes the `ssh` shell command row and its
declaration. `src/tdsh_ssh.c` is left in the tree untouched.

**Result.** The desktop image goes from `0x367ed0` to `0x3412c0` bytes
(159,760 bytes, 12% free to 16%), and neither wolfSSH nor wolfSSL contributes a
single linked object. Internal RAM is unchanged, because SSH was never resident;
what the retirement buys is flash and one server to maintain.

**Apply and revert.**

```sh
cd third_party/tdsh
git apply ../../patches/tdsh/0001-compile-out-ssh.patch     # apply
git apply -R ../../patches/tdsh/0001-compile-out-ssh.patch  # revert
```

**A clone needs this applied before it builds the current image.** The submodule
commit it applies to is the one this fork pins; if upstream moves the component
layout, re-roll the patch rather than editing the submodule in place, so the
change stays visible in one file instead of hiding in a dirty working tree.

**Still owed, and cosmetic:** the Network app lists an "SSH/SFTP" server row
that now refuses every start with a message about internal RAM. Hiding the row
means changing `apps/network.c`, which is shared with other ports, so it was not
done here.

## 0002-board-value-length.patch

Raises `TDSH_BOARD_VALUE_MAX` from 96 to 256.

**Why.** `board set` rejects any value of 96 characters or more, and an
allowlist of Reticulum identity hashes is 32 hex characters plus a separator
per entry -- so two devices (65 characters) fit and the third (98) does not.
The failure is loud only if you read the message: `board: keys are a-z 0-9 .
_ - and values one line without #`, which describes the key syntax and says
nothing about a too-long value. Measured by setting a three-hash list and
finding it unchanged after reboot.

**What it does.** One constant in `include/tdsh_board.h`. Nothing else changes;
the parser already handles the longer value.

**Apply.**

```sh
cd third_party/tdsh
git apply ../../patches/tdsh/0002-board-value-length.patch
```

## 0004-ssh-measurement.patch

**Measurement tooling, not a shipping change.** Applies to the pinned submodule
on its own (do NOT also apply 0001), and puts SSH back in the build with the
instrumentation that found the real fault.

**What it contains:** `tdsh_ssh.c` back in the component, with the server stack
cut to 12,288 (upstream's 18,432 is inherited with no measurement), a
`TD_SSH_MEASUREMENT` override that lowers the 64 KiB internal-RAM floor to
24 KiB so a start can be attempted at all, wolfSSH debug logging mirrored to
`/fs/ssh.log`, and `DEBUG_WOLFSSH` added to the **wolfssh_local** component.

**THE LIBRARY DEFINE IS THE IMPORTANT PART.** Defining `DEBUG_WOLFSSH` only on
the `tdsh` consumer compiles wolfSSH's own `WOLFSSH_LOG` calls to nothing,
because they are `#ifdef DEBUG_WOLFSSH` inside the library. The first trace
attempt produced literally zero output for that reason. A future cycle chasing
any wolfSSH fault should define it on `wolfssh_local` first.

**What it found (core-log entry 55):** SSH starts, listens, advertises
`SSH-2.0-wolfSSHv1.5.0`, negotiates algorithms, completes `KeyAgreeCurve25519_server`
successfully, and then fails in `SignHEcdsa()`: `wc_ecc_sign_hash()` returns
non-MP_OKAY, surfaced as `WS_ECC_E` (-1033). The client waits for
`SSH2_MSG_KEX_ECDH_REPLY` and sees the connection closed. Regenerating the host
key does not help. Removing `WOLFSSL_SMALL_STACK` does not help and overflows
the stack instead.

**So memory is NOT the blocker**, which is what entries 34-40 assumed. The
server ran at 12,288 stack with 33 KB internal RAM free and zero allocator
guard errors.

## WHICH PATCHES SHIP — read this first

```
0002-board-value-length.patch      SHIPS. Applies to the pinned submodule.
0005-ssh-on-with-arena-heap.patch  SHIPS. Applies after 0002.
0006-ssh-shell-session-and-stack.patch SHIPS. Applies after 0005.
```

**0001 and 0004 are history, not shipping.** 0001 compiled SSH out of the build
(entry 40's decision) and 0004 was the instrumented measurement build that
found the fault. 0005 restores SSH and fixes it, so neither applies any more:
0005 replaces the file 0001 swaps out, and contains none of 0004's debug flags.

## 0005-ssh-on-with-arena-heap.patch

**SSH is back in the shipping image, on by default, and it works.** This is the
patch that makes `ssh root@<watch>` a real login instead of a connection that
closes at key exchange.

**THE BUG WAS NOT WHERE FIVE ENTRIES LOOKED.** wolfSSL's `settings.h`, in its
`WOLFSSL_ESPIDF` branch, redefines `XMALLOC`/`XFREE`/`XREALLOC` to
`pvPortMalloc`/`vPortFree`/`realloc` **unconditionally**. Those macros are
evaluated at the call site, so they overrode every allocator this port installs
with `wolfSSL_SetAllocators()` at `ssh start`. The 64 KiB PSRAM arena was
allocated, registered, and never used -- every wolfSSH buffer and every wolfSSL
bignum temporary came out of internal RAM instead. During a handshake that left
9,419 bytes free and a 4,864-byte largest block, and `wc_ecc_sign_hash()` under
`WOLFSSL_SMALL_STACK` returned `MEMORY_E` (-125) because it could not find a
376-byte block. The symptom was an ECDSA signing failure; the cause was a
displaced malloc.

**The fix is `XMALLOC_USER`**, which makes `wolfcrypt/types.h` declare
`XMALLOC`/`XREALLOC`/`XFREE` as functions the application provides. `tdsh_ssh.c`
implements all three on the arena.

**It looked like the arena was working**, which is why this hid for so long:
`ssh status` reported the arena as allocated and in PSRAM. The tell was
`used 0` after a full handshake -- the arena was registered and idle. A
`ssh selftest` that calls `wc_ecc_sign_hash` directly passes even on the broken
build, because it runs before the server task exists and gets the default heap;
the fault only appears when internal RAM is already exhausted by the server.

## What 0005 changes

- `user_settings.h`: `XMALLOC_USER` plus the reasoning; the arena is now
  wolfSSL's real heap.
- `tdsh_ssh.c`:
  - `XMALLOC`/`XREALLOC`/`XFREE` on the arena, created lazily on first
    allocation (wolfSSH_Init allocates before any server start).
  - **A recursive mutex around the arena.** `multi_heap` is not thread-safe and
    two tasks allocate from it by design (server and shell). Taken before the
    lazy creation so two tasks cannot both register the same heap.
  - Server stack `18432 -> 13312`, from measurement: 8,700 used at worst over
    real handshakes, plus the port's 4,096 arbitrary-code headroom because this
    task runs `tdsh_execute_line()` and therefore `py`.
  - Internal-RAM floor `64 KiB -> 24 KiB`. The 64 KiB was never measured.
  - `ssh status` prints live arena and stack figures, so the constants above
    can be checked rather than trusted.
- `wolfssh_local/CMakeLists.txt`: a comment recording that `DEBUG_WOLFSSH` and
  `DEBUG_WOLFSSL` must be defined **on this component**, not on the consumer.

## Measured, entry 56

```
handshake         8/8, 722-1038 ms
server stack      13,312 bytes, 4,500 unused at worst   (was 18,432 inherited)
arena peak        40 KB of 64 KB, zero exhaustions, zero guard errors
internal RAM      32,435 free while serving
leak check        arena used 528 after 8 sessions, unchanged
```
