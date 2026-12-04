#!/usr/bin/env python3
"""Fork/setsid a command, redirect stdout/stderr to a log, and return."""
import os
import sys


def daemonize(argv, log_path):
    pid = os.fork()
    if pid:
        return pid

    os.setsid()
    os.chdir("/")

    devnull = os.open("/dev/null", os.O_RDONLY)
    os.dup2(devnull, 0)
    os.close(devnull)

    log = os.open(log_path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    os.dup2(log, 1)
    os.dup2(log, 2)
    os.close(log)

    os.execv(argv[0], argv)
    os._exit(127)


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit(f"usage: {sys.argv[0]} LOG CMD [ARG...]")
    child = daemonize(sys.argv[2:], sys.argv[1])
    print(child)
