"""Integration tests for the five UDP executables. Run with the build directory."""
import re
import signal
import socket
import struct
import threading
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BUILD = Path(sys.argv[1]).resolve()
FRAME = re.compile(r"Поле после такта (\d+),")
RESULT = re.compile(r"Игра завершена на такте (\d+): (.+), счёт (\d+)")


class FaultLink(threading.Thread):
    """Lose one welcome, one middle fragment and one ACK, duplicate a phase result."""
    def __init__(self, port):
        super().__init__()
        self.server = ("127.0.0.1", int(port))
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.1)
        self.port = str(self.sock.getsockname()[1])
        self.stop_requested = threading.Event()
        self.dropped = set()
        self.duplicated = False

    def run(self):
        client = None
        while not self.stop_requested.is_set():
            try:
                data, addr = self.sock.recvfrom(2048)
            except socket.timeout:
                continue
            _, kind, _, _, _, offset = struct.unpack_from("=6I", data)
            if addr == self.server:
                if (kind in (5, 9) or (kind == 8 and offset)) and kind not in self.dropped:
                    self.dropped.add(kind)
                    continue
                self.sock.sendto(data, client)
            else:
                client = addr
                self.sock.sendto(data, self.server)
                if kind == 3 and not self.duplicated:
                    self.sock.sendto(data, self.server)
                    self.duplicated = True

    def close(self):
        self.stop_requested.set()
        self.join()
        self.sock.close()


class Game:
    def __init__(self, directory):
        self.directory = Path(directory)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = str(sock.getsockname()[1])
        self.children = []
        self.link = None

    def start(self, role, *args, port=None):
        path = self.directory / f"{len(self.children)}-{role}.log"
        with path.open("wb") as log:
            child = subprocess.Popen([BUILD / f"si-{role}", "127.0.0.1", port or self.port, *args],
                                     stdout=log, stderr=subprocess.STDOUT)
        self.children.append(child)
        child.log = path
        return child

    def close(self):
        for child in self.children:
            if child.poll() is None:
                child.kill()
            child.wait()
        if self.link:
            self.link.close()


def output(child):
    return child.log.read_bytes().decode(errors="replace")


def wait_for(child, needle):
    deadline = time.monotonic() + 8
    while needle not in output(child):
        if child.poll() is not None or time.monotonic() >= deadline:
            raise AssertionError(f"Ожидалось {needle!r}\n{output(child)[-2000:]}")
        time.sleep(0.005)


def run(game, options, aliens, mode="normal"):
    server = game.start("server", *options)
    wait_for(server, "Сервер UDP слушает")
    viewer = game.start("observer")
    wait_for(viewer, "Подключён")
    clients = {}
    for role in ["formation", "cannon"] + ["alien"] * aliens:
        if mode == "loss" and role == "cannon":
            game.link = FaultLink(game.port)
            game.link.start()
            clients[role] = game.start(role, port=game.link.port)
        else:
            clients[role] = game.start(role)

    if mode == "restart":
        second = game.start("observer")
        wait_for(second, "Поле после такта 2,")
        second.send_signal(signal.SIGINT)
        assert second.wait(3) == 130
        for role in ["formation", "cannon", "alien"]:
            child = clients[role]
            child.kill()
            child.wait()
            wait_for(server, "место " + re.search(r"место (\d+)", output(child))[1] + " свободно")
            clients[role] = game.start(role)
            wait_for(clients[role], "Подключён")
        second = game.start("observer")
        wait_for(second, "Поле после такта")
    if mode == "interrupt":
        wait_for(viewer, "Поле после такта 2,")
        server.send_signal(signal.SIGINT)

    assert server.wait(30) == (130 if mode == "interrupt" else 0), output(server)[-2000:]
    for child in game.children:
        if child is server or child.returncode in (-signal.SIGKILL, 130):
            continue
        assert child.wait(5) == 0, output(child)[-2000:]
    result = RESULT.search(output(server))
    assert result and result[0] in output(viewer)
    if mode == "restart":
        assert result[0] in output(second)
    if mode == "loss":
        assert game.link.dropped == {5, 8, 9} and game.link.duplicated
    print(result[0], flush=True)
    return result.groups(), output(viewer).split("Поле после такта", 1)[1]


def scenario(options, aliens, mode="normal"):
    with tempfile.TemporaryDirectory() as directory:
        game = Game(directory)
        try:
            return run(game, options.split(), aliens, mode)
        finally:
            game.close()


if __name__ == "__main__":
    cases = [
        ("", 24, ("71", "победа — все пришельцы уничтожены", "240")),
        ("--strategy random --fire-rate 40 --lives 1", 24, ("18", "поражение — пушка уничтожена", "0")),
        ("--ammo 0 --fire-rate 0 --formation-period 1 --formation-speed 3 --height 8 --rows 1",
         8, ("34", "поражение — пришельцы достигли нижней границы", "0")),
        ("--ticks 10", 24, ("10", "исчерпано предельное число тактов", "30")),
    ]
    for args, count, expected in cases:
        assert scenario("--delay 0 " + args, count)[0] == expected
    args = "--rows 1 --cols 2 --ammo 0 --extended --delay 60 --ticks 18"
    reference = scenario(args, 2)
    resumed = scenario(args, 2, "restart")
    assert reference == resumed
    assert FRAME.findall("Поле после такта" + resumed[1]) == list(map(str, range(19)))
    scenario(args, 2, "interrupt")
    loss_args = "--width 100 --height 50 --rows 1 --cols 2 --ticks 12 --delay 50"
    assert scenario(loss_args, 2) == scenario(loss_args, 2, "loss")
