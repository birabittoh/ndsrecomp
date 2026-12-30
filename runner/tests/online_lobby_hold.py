"""Runs online_lobby_test's host-hold and guest-hold against a local lobby
server and freezes one side's connection to it mid-session: the players'
link has to carry on.

    python online_lobby_hold.py <online_lobby_test> <recomp-net-server> [workdir]

Not a ctest, for the same reason online_lobby_test is not: it needs a
recomp-net-server built from source.
"""
import os
import pathlib
import socket
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

FREEZE_AT = 3  # seconds after both sides are linked


class Proxy:
    """TCP proxy whose open connections can be frozen (nothing passes, no
    error), then closed towards the server, as a dead network path looks."""

    def __init__(self, server_port):
        self.pairs = []
        self.server_port = server_port
        self.listener = socket.create_server(("127.0.0.1", 0))
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            client, _ = self.listener.accept()
            server = socket.create_connection(("127.0.0.1", self.server_port))
            pair = {"client": client, "server": server, "frozen": False}
            self.pairs.append(pair)
            for a, b in ((client, server), (server, client)):
                threading.Thread(target=self._pump, args=(pair, a, b),
                                 daemon=True).start()

    @staticmethod
    def _pump(pair, src, dst):
        try:
            while data := src.recv(65536):
                if not pair["frozen"]:
                    dst.sendall(data)
        except OSError:
            pass
        if not pair["frozen"]:
            for s in (src, dst):
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    def freeze(self):
        for pair in self.pairs:
            pair["frozen"] = True
            try:
                pair["server"].shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def run(case, test, server, work, index):
    port = 18765 + index
    turn = 34780 + index
    work = work / case  # the server keeps its database there
    work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, BIND_ADDR=f"127.0.0.1:{port}",
               REQUIRE_AUTH="false",
               NDS_ONLINE_TURN=f"127.0.0.2:{turn}:test:secret",
               NDS_TEST_TURN_PORT=str(turn))
    proxies = {"host": Proxy(port), "guest": Proxy(port)}
    out = {n: open(work / f"{n}.log", "w+")
           for n in ("server", "host", "guest")}
    procs = [subprocess.Popen([server], cwd=work, env=env,
                              stdout=out["server"], stderr=out["server"])]
    try:
        time.sleep(2)
        for name in ("host", "guest"):
            via = proxies[name].listener.getsockname()[1]
            procs.append(subprocess.Popen(
                [test, f"{name}-hold", f"ws://127.0.0.1:{via}"], env=env,
                stdout=out[name], stderr=out[name]))
        log = work / "guest.log"
        deadline = time.time() + 60
        while "guest: In" not in log.read_text() and time.time() < deadline:
            time.sleep(0.2)
        time.sleep(FREEZE_AT)
        proxies[case].freeze()
        code = procs[2].wait(timeout=200)
        procs[1].wait(timeout=60)
        return code
    finally:
        for p in procs:
            p.kill()
        for f in out.values():
            f.close()


def main():
    test, server = (str(pathlib.Path(a).resolve()) for a in sys.argv[1:3])
    work = pathlib.Path(sys.argv[3] if len(sys.argv) > 3 else ".").resolve()
    cases = ("host", "guest")
    with ThreadPoolExecutor(len(cases)) as pool:
        codes = list(pool.map(lambda c: run(c, test, server, work,
                                            cases.index(c)), cases))
    for case, code in zip(cases, codes):
        print(f"{case} loses the lobby server: {'FAIL' if code else 'PASS'}")
    sys.exit(any(codes))


if __name__ == "__main__":
    main()
