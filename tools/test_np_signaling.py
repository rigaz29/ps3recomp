#!/usr/bin/env python3
"""sceNpSignaling between two players, through tools/np_signaling_server.py.

Builds libs/network/tests/test_np_signaling.c with the signaling client, starts the server on a free port, and runs
the test twice at once, as PlayerA (P2P port 37658) and PlayerB (37659: a game running here keeps 3658), each with a real UDP socket for its P2P
socket: each activates a connection to the other, both see ESTABLISHED and EXT_MUTUAL_ACTIVATED with the other's
address and port once the punches are answered, datagrams go both ways, and A sees B leave (DEAD,
TERMINATED_BY_PEER). Then the same pair with PS3_NP_SIGNALING_RELAY=1, the datagrams through the server's relay. A
run with no server ends its activation DEAD (PEER_UNREACHABLE). Then two matches in a row, each with a context of its
own, one player ready for the second a while before the other: both connect in both. The last gives four players made-up addresses, two of
them the same and two unknown: the title has a different one for each, and keeps it when a player moves.

It needs a host C compiler (under CI=1 a missing one fails instead of skipping).

Usage:
    python3 tools/test_np_signaling.py
"""

import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
import np_signaling_server  # noqa: E402

SOURCES = [os.path.join(ROOT, "libs", "network", "tests", "test_np_signaling.c"),
           os.path.join(ROOT, "libs", "network", "np_signal_client.c")]


def _cc():
    return (shutil.which(os.environ.get("CC", "cc")) or shutil.which("clang")
            or shutil.which("gcc"))


def main():
    cc = _cc()
    if cc is None:
        if os.environ.get("CI"):
            print("FAIL: no C compiler found")
            return 1
        print("skip test_np_signaling: no C compiler")
        return 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "test_np_signaling" + (".exe" if os.name == "nt" else ""))
        cmd = [cc, "-std=gnu17", "-w", "-I" + os.path.join(ROOT, "include"), "-o", exe] + SOURCES
        if os.name == "nt":
            cmd.append("-lws2_32")
        else:
            cmd.append("-lpthread")
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL: fixture did not build")
            print((r.stdout + r.stderr)[-4000:])
            return 1

        rc = 0
        for relay in (False, True):
            log = []
            srv = np_signaling_server.start(port=0, log=log.append)
            try:
                base = dict(os.environ, PS3_NP_SIGNALING_SERVER="127.0.0.1:%d" % srv.port,
                            PS3_NP_SIGNALING_DELAY_MS="100")
                base.pop("PS3_NP_SIGNALING_RELAY", None)
                if relay:
                    base["PS3_NP_SIGNALING_RELAY"] = "1"
                runs = {
                    "a": dict(base, PS3_NP_ONLINE_ID="PlayerA", PS3_NET_P2P_PORT="37658", PEER_NAME="PlayerB",
                              PEER_PORT="37659"),
                    "b": dict(base, PS3_NP_ONLINE_ID="PlayerB", PS3_NET_P2P_PORT="37659", PEER_NAME="PlayerA",
                              PEER_PORT="37658"),
                }
                procs = {k: subprocess.Popen([exe, k], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                             text=True) for k, env in runs.items()}
                for k, p in procs.items():
                    out, _ = p.communicate(timeout=90)
                    print("--- %s%s ---" % (k, " (relay)" if relay else ""))
                    sys.stdout.write(out)
                    rc = rc or p.returncode
            finally:
                srv.stop()
            print("--- server%s ---" % (" (relay)" if relay else ""))
            print("\n".join(log))
            if relay and not any(line.startswith("relaying") for line in log):
                print("FAIL: the server relayed nothing")
                rc = 1
        srv = np_signaling_server.start(port=0, log=lambda text: None)
        try:
            base = dict(os.environ, PS3_NP_SIGNALING_SERVER="127.0.0.1:%d" % srv.port, PS3_NP_SIGNALING_DELAY_MS="100")
            base.pop("PS3_NP_SIGNALING_RELAY", None)
            procs = []
            for i, waits in enumerate((("3000", "3800"), ("3800", "3000"))):      # either one first, both at once
                for me, peer in ((0, 1), (1, 0)):
                    names, ports = ("Again%dA" % i, "Again%dB" % i), (37660 + 2 * i, 37661 + 2 * i)
                    env = dict(base, PS3_NP_ONLINE_ID=names[me], PS3_NET_P2P_PORT=str(ports[me]),
                               PEER_NAME=names[peer], PEER_PORT=str(ports[peer]))
                    procs.append((names[me], subprocess.Popen([exe, "again", waits[me]], env=env, text=True,
                                                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)))
            for name, p in procs:
                out, _ = p.communicate(timeout=60)
                print("--- two matches, %s ---" % name)
                sys.stdout.write(out)
                rc = rc or p.returncode
        finally:
            srv.stop()
        env = {k: v for k, v in os.environ.items() if k != "PS3_NP_SIGNALING_SERVER"}
        env.update(PS3_NP_ONLINE_ID="PlayerA")
        env.update(PS3_NET_P2P_PORT="37658")
        for role in ("offline", "addresses"):
            p = subprocess.run([exe, role], env=env, capture_output=True, text=True, timeout=60)
            print("--- %s ---" % role)
            sys.stdout.write(p.stdout + p.stderr)
            rc = rc or p.returncode
        print("PASS" if rc == 0 else "FAIL")
        return 1 if rc else 0


if __name__ == "__main__":
    sys.exit(main())
