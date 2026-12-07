#!/usr/bin/env python3
"""Локальный запуск всех ролей; в терминале показывается вывод наблюдателя."""
from pathlib import Path
import signal
import subprocess
import sys
import time


def wait_for_log(path, marker, process):
    deadline = time.monotonic() + 5
    while process.poll() is None and time.monotonic() < deadline:
        if path.exists() and marker in path.read_text(encoding="utf-8"):
            return
        time.sleep(0.02)
    if process.poll() is not None:
        raise RuntimeError(f"Процесс {process.pid} завершился с кодом {process.returncode}.")
    raise RuntimeError(f"Не дождались записи журнала {marker!r}.")


def main():
    address, port, source, delay, rule, log, wait = sys.argv[1:]
    participants, lots = map(int, Path(source).read_text().split()[:2])
    endpoint = ["-a", address, "-p", port]
    processes = []
    owner = subprocess.Popen(
        ["./auctioneer", *endpoint, "-f", source, "-d", delay, "-r", rule,
         "-l", log, "-w", wait], stdout=subprocess.DEVNULL, start_new_session=True)
    processes.append(owner)
    try:
        # Проверяем готовность именно своего сервера, не подключаясь к чужому порту.
        journal = Path(log)
        wait_for_log(journal, f"PID {owner.pid}.", owner)
        observer = subprocess.Popen(["./observer", *endpoint], start_new_session=True)
        processes.append(observer)
        wait_for_log(journal, "Подключение: наблюдатель.", observer)
        for program, count in [("participant", participants), ("lot", lots)]:
            for index in range(1, count + 1):
                processes.append(subprocess.Popen(
                    ["./" + program, *endpoint, "-i", str(index)],
                    stdout=subprocess.DEVNULL, start_new_session=True))
        status = owner.wait()
        return status if all(process.wait(timeout=5) == status for process in processes[1:]) else 1
    except KeyboardInterrupt:
        owner.send_signal(signal.SIGINT)
        owner.wait(timeout=5)
        return 130
    except (RuntimeError, subprocess.TimeoutExpired) as error:
        print(error, file=sys.stderr)
        return 1
    finally:
        if owner.poll() is None:
            owner.terminate()
        for process in processes:
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


if __name__ == "__main__":
    sys.exit(main())
