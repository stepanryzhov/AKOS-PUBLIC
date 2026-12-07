#!/usr/bin/env python3
"""Сценарии аукциона и проверки UDP. Запуск: make test."""
from contextlib import contextmanager
import re
from pathlib import Path
import signal
import socket
import subprocess
from threading import Event, Thread
import time

from log_checks import check_log

RESULTS = Path("tests/results")
RESULTS.mkdir(exist_ok=True)
passed = 0


def wait_for(path, text, process, count=1):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        contents = path.read_text() if path.exists() else ""
        if contents.count(text) >= count:
            return contents
        assert process.poll() is None, (path, text, contents)
        time.sleep(0.005)
    raise AssertionError(f"Не дождались {text!r} в {path}")


@contextmanager
def lossy_relay(port, requests=(), replies=()):
    """Пересылает UDP между одним клиентом и сервером, теряя заданные пакеты по одному разу."""
    server = ("127.0.0.1", port)
    drop_requests, drop_replies = set(requests), set(replies)
    stop = Event()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as bridge:
        bridge.bind(("127.0.0.1", 0))
        bridge.settimeout(0.05)

        def forward():
            client = None
            number = verb = b""
            while not stop.is_set():
                try:
                    packet, sender = bridge.recvfrom(2048)
                except TimeoutError:
                    continue
                packet_number, _, payload = packet.partition(b" ")
                if sender == server:
                    tag = b"DONE" if payload.startswith(b"DONE ") else b""
                    if not tag and packet_number == number:
                        tag = verb
                    if tag in drop_replies:
                        drop_replies.remove(tag)
                    elif client:
                        bridge.sendto(packet, client)
                else:
                    client = sender
                    number = packet_number
                    verb = payload.split(b" ", 1)[0]
                    if verb in drop_requests:
                        drop_requests.remove(verb)
                    else:
                        bridge.sendto(packet, server)

        thread = Thread(target=forward)
        thread.start()
        try:
            yield bridge.getsockname()[1]
            assert not drop_requests and not drop_replies
        finally:
            stop.set()
            thread.join()


class Session:
    def __init__(self, name, rule=0, data=None, delay=30, wait=5):
        self.name, self.rule = name, rule
        self.data = data if data is not None else Path(f"tests/data/{name}.txt").read_text()
        self.path = RESULTS / f"{name}_r{rule}"
        self.log = self.path.with_suffix(".log")
        self.log.unlink(missing_ok=True)
        self.source = self.path.with_suffix(".txt")
        self.source.write_text(self.data)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.endpoint = ["-a", "127.0.0.1", "-p", str(self.port)]
        self.processes, self.files, self.detached = [], [], {}
        self.delay, self.wait = delay, wait

    def launch(self, program, index=None, port=None):
        output = self.path.with_name(f"{self.path.name}_{program}_{len(self.processes)}.log")
        stream = output.open("w")
        self.files.append(stream)
        endpoint = self.endpoint if port is None else ["-a", "127.0.0.1", "-p", str(port)]
        args = ["./" + program, *endpoint]
        if index is not None:
            args += ["-i", str(index)]
        if program == "auctioneer":
            args += ["-f", str(self.source), "-l", str(self.log), "-r", str(self.rule),
                     "-d", str(self.delay), "-w", str(self.wait)]
        process = subprocess.Popen(args, stdout=stream, stderr=subprocess.STDOUT,
                                   start_new_session=True)
        self.processes.append(process)
        return process, output

    def __enter__(self):
        self.owner, _ = self.launch("auctioneer")
        wait_for(self.log, "Ожидание процессов:", self.owner)
        return self

    def observer(self, port=None):
        process, output = self.launch("observer", port=port)
        wait_for(output, "КОНЕЦ СНИМКА", process)
        return process, output

    def workers(self):
        self.workers_by_role = {}
        for program, count in zip(("participant", "lot"), map(int, self.data.split()[:2])):
            for index in range(1, count + 1):
                process, _ = self.launch(program, index)
                self.workers_by_role[program, index] = process

    def detach(self, process, signum=signal.SIGTERM):
        process.send_signal(signum)
        expected = -signum if signum == signal.SIGKILL else 128 + signum
        assert process.wait(timeout=5) == expected
        self.detached[process] = expected

    def finish(self, expected=0):
        global passed
        for process in self.processes:
            assert process.wait(timeout=20) == self.detached.get(process, expected), self.path
        text = self.log.read_text()
        check_log(text, self.data, self.rule)
        passed += 1
        print(f"OK: {self.name}, резервы {self.rule}", flush=True)
        return text

    def __exit__(self, *_):
        if self.owner.poll() is None:
            self.owner.terminate()
        for process in self.processes:
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        for stream in self.files:
            stream.close()


def main():
    for name, rule in [("simple", 0), ("unsold", 0), ("deadline", 0), ("extension", 0),
                       ("reserves", 0), ("reserves", 1), ("refusal", 1)]:
        with Session(name, rule) as session:
            _, first = session.observer()
            _, second = session.observer()
            session.workers()
            text = session.finish()
            if name == "simple":
                assert "Лот 1: продан, победитель 1, цена 15." in text
            elif name in ("unsold", "deadline"):
                assert "Оплата:" not in text
            elif name == "extension":
                assert "Продление:" in text
            elif name == "reserves" and rule == 1:
                assert "Сохранение резерва:" in text
            elif name == "refusal":
                assert "Отказ: участник 1" in text and "Лот 1: продан, победитель 2" in text
            # Оба наблюдателя получают одинаковые события после начала торгов.
            marker = "Все процессы подключены. Начало торгов."
            assert first.read_text().split(marker)[1] == second.read_text().split(marker)[1]
            assert "=== ИТОГИ:" in first.read_text()

    data = "1 2 1 0 0\n100 0 4 0\n10 5 12\n20 5 40\n"
    with Session("reconnect", data=data, delay=40) as session:
        observer, _ = session.observer()
        session.observer()
        session.workers()
        wait_for(session.log, "Подготовка ставки:", session.owner)
        session.detach(session.workers_by_role["participant", 1])
        wait_for(session.log, "Пауза:", session.owner)
        participant, _ = session.launch("participant", 1)
        wait_for(session.log, "Принятие:", session.owner)
        assert session.log.read_text().count("Подготовка ставки:") == 1
        wait_for(session.log, "Резервирование: участник 1, лот 2", session.owner)
        session.detach(participant)
        wait_for(session.log, "Пауза:", session.owner, count=2)
        frozen = re.findall(r"=== t=(\d+) ===", session.log.read_text())[-1]
        time.sleep(0.12)
        assert re.findall(r"=== t=(\d+) ===", session.log.read_text())[-1] == frozen
        session.detach(session.workers_by_role["lot", 2], signal.SIGKILL)
        wait_for(session.log, "Отключение: лот 2", session.owner)
        session.detach(observer, signal.SIGINT)
        _, snapshot = session.observer()
        assert "Лот 1: продан" in snapshot.read_text()
        assert "потрачено 15, остаток 85, резерв 25" in snapshot.read_text()
        session.launch("participant", 1)
        session.launch("lot", 2)
        text = session.finish()
        assert "потрачено 40, остаток 60, резерв 0" in text

    with Session("paid_interrupt") as session:
        session.observer()
        session.workers()
        wait_for(session.log, "Оплата:", session.owner)
        session.owner.send_signal(signal.SIGTERM)
        text = session.finish(143)
        assert "Лот 1: продан" in text and "Лот 2: отменён" in text

    simple = Path("tests/data/simple.txt").read_text()
    with Session("protocol", data=simple, delay=60) as session:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
            client.settimeout(5)
            client.connect(("127.0.0.1", session.port))

            def request(packet):
                client.send(packet)
                reply = client.recv(2048)
                assert reply.startswith(packet.split(b" ", 1)[0] + b" STATE "), reply
                return reply

            # Длинный пакет и пакет с NUL целиком отбрасываются.
            client.send(b"1 JOIN 1 1" + b" " * 1200)
            assert b"PARTICIPANT " in request(b"2 JOIN 1 1")
            client.send(b"3 VIEW\0 VIEW")
            view = request(b"4 VIEW")
            assert request(b"4 VIEW") == view
            duplicate = subprocess.run(["./participant", *session.endpoint, "-i", "1"],
                                       capture_output=True, timeout=5)
            assert duplicate.returncode == 1 and "номер уже подключён" in duplicate.stderr.decode()
            session.launch("lot", 1)
            wait_for(session.log, "Открытие:", session.owner)
            plan = b"5 PLAN 1 15 1"
            planned = request(plan)
            assert request(plan) == planned
            due = re.search(r"поступит t=(\d+)", session.log.read_text())[1]
            wait_for(session.log, f"=== t={due} ===", session.owner)
            request(b"6 BID")
            client.send(plan)  # Старая команда не должна подготовить ставку повторно.
            request(b"7 VIEW")
            client.send(b"8 BYE")
            wait_for(session.log, "Отключение: участник 1", session.owner)
            client.send(b"2 JOIN 1 1")  # Поздний дубликат не восстанавливает ушедшего клиента.
            assert b"PARTICIPANT " in request(b"9 JOIN 1 1")
            client.send(b"10 BYE")
        wait_for(session.log, "Отключение: участник 1", session.owner, count=2)
        session.launch("participant", 1)
        text = session.finish()
        assert text.count("Подготовка ставки:") == text.count("Принятие:") == 1

    with Session("udp_loss", data=simple) as session:
        session.observer()
        with lossy_relay(session.port, requests=[b"JOIN"], replies=[b"BID", b"DONE"]) as port:
            session.launch("participant", 1, port=port)
            session.launch("lot", 1)
            text = session.finish()
            assert text.count("Подготовка ставки:") == text.count("Принятие:") == 1

    with Session("timeout", data=simple, wait=1) as session:
        session.observer()
        session.finish(1)

    largest = "32 32 32 1000 1\n" + "1000000 1 1000 1\n" * 32 + "1000000 1000000 1000\n" * 32
    with Session("large_snapshot", data=largest, wait=1) as session:
        with lossy_relay(session.port, replies=[b"WATCH", b"DONE"]) as port:
            _, output = session.observer(port=port)
            session.finish(1)
        snapshot, events = output.read_text().split("=== КОНЕЦ СНИМКА")
        assert re.findall(r"^Лот (\d+):", snapshot, flags=re.M) == list(map(str, range(1, 33)))
        assert re.findall(r"^Участник (\d+):", snapshot, flags=re.M) == list(map(str, range(1, 33)))
        assert events.count("=== ИТОГИ:") == 1

    # Диапазоны аргументов и защита исходных данных от перезаписи журналом.
    for args in [["-p", "0"], ["-d", "-1"], ["-r", "2"], ["-a", "bad"],
                 ["-f", "tests/data/simple.txt", "-l", "tests/data/simple.txt"]]:
        source = Path("tests/data/simple.txt").read_bytes()
        result = subprocess.run(["./auctioneer", "-a", "127.0.0.1", "-p", "5000", *args],
                                capture_output=True, timeout=5)
        assert result.returncode == 1 and result.stderr
        assert Path("tests/data/simple.txt").read_bytes() == source
    print(f"Все {passed} сценариев и проверки ошибок пройдены.")


if __name__ == "__main__":
    main()
