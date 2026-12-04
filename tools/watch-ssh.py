#!/usr/bin/env python3
"""Run shell commands on the watch over SSH instead of the USB mirror.

    tools/watch-ssh.py 'mem tasks'
    tools/watch-ssh.py 'mem heap' 'bt status' 'ssh status'
    tools/watch-ssh.py -H 10.10.0.18 'gps raw 6'

WHY THIS EXISTS. Every diagnostic in this project until now came back through
the USB mirror, which is a 40x26 terminal: `mem tasks` alone is 22 rows of
40 characters and scrolled off before it could be read, and `core-log` entry 37
records that limitation costing a cycle. SSH returns PLAIN TEXT with no column
wrap, so a table arrives as a table.

FOUR THINGS ABOUT THIS SERVER, EACH MEASURED RATHER THAN ASSUMED:

  1. ONE CHANNEL PER CONNECTION. `exec_command()` works once; a second one on
     the same transport fails with `Secsh channel 1 open FAILED: Administratively
     prohibited`, and the connection then dies with EOFError. That reads like an
     auth or firewall problem and is neither. This tool opens ONE shell channel
     and sends every command through it.

  2. `invoke_shell()` WITH NO PTY is the mode that works. With a pty the server
     drives the desktop's full-screen renderer and what comes back is an ANSI
     repaint of the Terminal window, not command output. Without one it is
     line-based, and the prompt is `root@twatch:~#` with SGR colour codes that
     this tool strips.

  3. NO PIPES. The command line is parsed by tdsh, which implements redirection
     but not `|`: `mem heap | head -4` fails with `tdsh: open '-4': No such file
     or directory`. Run the whole command and take what you need in Python, or
     redirect to a file on the board and read it back.

  4. THE SERVER TAKES ONE CLIENT AT A TIME (Escapement SSH-003). A session that
     is not closed holds the only slot and later attempts complete the TCP
     handshake and then get no banner. This tool always closes in a finally, and
     `--ping` exists to check the slot without running anything.

THE SERVER IS NOT STARTED AT BOOT (`ssh.autostart = 0`). After a reboot, start
it from the glass, from the USB shell, or over telnet — telnet lands in the
desktop's Terminal window, so keystrokes there go through the desktop parser.

Credential: --pass, else WATCH_PASS, else WATCH_PASS_FILE, else
~/Desktop/passwd.txt — the same order sftp-put.py uses, and for the same reason
recorded there. Nothing here prints the password.
"""
import argparse
import os
import re
import sys

import paramiko

DEFAULT_HOST = os.environ.get("WATCH_HOST", "10.10.0.18")
DEFAULT_USER = os.environ.get("WATCH_USER", "root")
PROMPT = re.compile(r"root@[\w.-]+:.*?#\s*$")

# SGR and cursor controls only; the bytes this server sends for output are plain.
ANSI = re.compile(r"\x1b\[[0-9;]*[a-zA-Z]|\x1b\][^\x07]*\x07|\x1b[()][A-B0-9]")


def password(args):
    if args.password:
        return args.password
    pw = os.environ.get("WATCH_PASS")
    if pw:
        return pw
    for path in (os.environ.get("WATCH_PASS_FILE"),
                 os.path.expanduser("~/Desktop/passwd.txt")):
        if not path:
            continue
        try:
            with open(path) as f:
                return f.read().strip()
        except OSError:
            continue
    return ""


def clean(text):
    text = ANSI.sub("", text)
    # The server answers CRLF; the terminal it emulates is not this process.
    text = text.replace("\r\n", "\n").replace("\r", "")
    out = []
    for line in text.split("\n"):
        # Drop the echoed command and the trailing prompt.
        if PROMPT.search(line):
            continue
        out.append(line.rstrip())
    return "\n".join(out).strip("\n")


def run(host, user, pw, commands, timeout=20.0, verbose=False):
    """One connection, one shell channel, every command through it."""
    client = paramiko.SSHClient()
    # The watch presents a per-device ECDSA host key that changes when the
    # device is reflashed; pinning it would make a normal flash look like an
    # attack. This is a LAN instrument, not a public endpoint.
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    results = []
    channel = None
    try:
        client.connect(host, port=22, username=user, password=pw,
                       timeout=timeout, banner_timeout=timeout,
                       auth_timeout=timeout, allow_agent=False,
                       look_for_keys=False)
        channel = client.get_transport().open_session()
        channel.settimeout(timeout)
        channel.invoke_shell()          # no pty: see note 2 in the docstring
        # The banner and the first prompt arrive unprompted.
        _drain(channel, 1.5)

        for cmd in commands:
            if verbose:
                sys.stderr.write(">>> %s\n" % cmd)
            channel.send(cmd + "\n")
            text = _drain(channel, timeout)
            # The echo of the command is the first line; drop it.
            lines = text.split("\n")
            if lines and lines[0].strip() == cmd.strip():
                lines = lines[1:]
            results.append((cmd, clean("\n".join(lines))))
    finally:
        try:
            if channel is not None:
                channel.close()
        finally:
            client.close()
    return results


def _drain(channel, timeout):
    """Read until the prompt comes back, or the timeout expires."""
    buf = ""
    while True:
        if channel.recv_ready():
            buf += channel.recv(65536).decode("utf-8", "replace")
            if PROMPT.search(buf.split("\n")[-1] if buf else ""):
                # One more short read picks up anything already in flight.
                if not channel.recv_ready():
                    break
        else:
            if PROMPT.search(buf.split("\n")[-1] if buf else "") and buf:
                break
            # Nothing pending and no prompt yet: wait briefly.
            try:
                channel.settimeout(0.2)
                d = channel.recv(65536)
                if not d:
                    break
                buf += d.decode("utf-8", "replace")
            except Exception:
                break
    return buf


def main():
    ap = argparse.ArgumentParser(description="Run shell commands on the watch over SSH")
    ap.add_argument("commands", nargs="*", help="commands, one shell command each")
    ap.add_argument("-H", "--host", default=DEFAULT_HOST)
    ap.add_argument("-u", "--user", default=DEFAULT_USER)
    ap.add_argument("-p", "--password", dest="password", default=None)
    ap.add_argument("-t", "--timeout", type=float, default=20.0)
    ap.add_argument("--ping", action="store_true",
                    help="connect and close, to test the single SSH slot")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    pw = password(args)
    if not pw:
        sys.exit("no password: set WATCH_PASS_FILE or pass --password")

    if args.ping:
        try:
            c = paramiko.SSHClient()
            c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
            c.connect(args.host, port=22, username=args.user, password=pw,
                      timeout=args.timeout, allow_agent=False, look_for_keys=False)
            banner = c.get_transport().remote_version
            c.close()
            print("ok: %s %s" % (args.host, banner))
        except Exception as exc:
            sys.exit("FAILED: %s: %s" % (type(exc).__name__, exc))
        return

    if not args.commands:
        sys.exit("no commands; see --help")
    if len(args.commands) > 1:
        pass    # several commands is fine: they share one channel
    for cmd, text in run(args.host, args.user, pw, args.commands, args.timeout):
        print("$ " + cmd)
        print(text)
        print()


if __name__ == "__main__":
    main()
