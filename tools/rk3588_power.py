#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
tools/rk3588_power.py — 通过 CH340 串口模块控制 RK3588 板子的电源

硬件接法（当前这台机器）：
    /dev/ttyUSB0  -> 板子调试串口（1500000 8N1）
    /dev/ttyUSB1  -> USB 转串口模块，TX 接继电器控制端
                     TX 保持低电平（UART break） = 断电
                     TX 空闲高电平                = 上电

所以 "断电" 不是发某个魔术字节，而是**把 TX 拉低并保持住**：
发送 break（TIOCSBRK）后必须让进程一直占着串口，否则进程一退出
串口关闭、TX 回到高电平，板子会立刻重新上电。

用法：
    tools/rk3588_power.py on             # 上电（释放 break）
    tools/rk3588_power.py off            # 断电（后台进程保持 break）
    tools/rk3588_power.py cycle          # 断电 1.5s 再上电
    tools/rk3588_power.py cycle --hold 3 --wait 20
    tools/rk3588_power.py status

环境变量：
    RK3588_POWER_PORT  默认 /dev/ttyUSB1
    RK3588_IFACE       默认 enx207bd2d4d4e9（用于 --wait 等载波/status）
"""

import argparse
import errno
import fcntl
import os
import signal
import subprocess
import sys
import time

DEFAULT_PORT = "/dev/ttyUSB1"
DEFAULT_IFACE = "enx207bd2d4d4e9"

# Linux asm-generic/ioctls.h（Python 的 termios 没导出这两个）
TIOCSBRK = 0x5427
TIOCCBRK = 0x5428

def _pidfile(port):
    return "/tmp/rk3588-power-{}.pid".format(port.replace("/", "_"))


def _carrier(iface):
    try:
        with open("/sys/class/net/{}/carrier".format(iface)) as f:
            return f.read().strip() == "1"
    except OSError:
        return None


def _open(port):
    import serial

    s = serial.Serial(port, 9600, timeout=0.1)
    # 继电器只认 TX 电平；DTR/RTS 保持低，避免某些模块把它们也接到控制端。
    s.dtr = False
    s.rts = False
    return s


def _assert_break(s):
    fcntl.ioctl(s.fileno(), TIOCSBRK)


def _release_break(s):
    fcntl.ioctl(s.fileno(), TIOCCBRK)


def _alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError as e:
        return e.errno == errno.EPERM


def _read_pid(path):
    try:
        with open(path) as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


def _holder_main(port):
    """子进程：占住串口并保持 break，直到收到 SIGTERM。"""
    s = _open(port)
    _assert_break(s)

    path = _pidfile(port)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(str(os.getpid()))
    os.replace(tmp, path)

    stopping = False

    def stop(signum, frame):
        nonlocal stopping
        if stopping:
            return
        stopping = True
        try:
            _release_break(s)
        except OSError:
            pass
        try:
            s.close()
        except Exception:
            pass
        try:
            os.unlink(path)
        except OSError:
            pass
        sys.exit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGHUP, stop)

    while True:
        time.sleep(0.5)


def cmd_off(args):
    pid = _read_pid(_pidfile(args.port))
    if pid and _alive(pid):
        print("already off (holder pid {})".format(pid))
        return 0

    # 清掉陈旧的 pid 文件
    try:
        os.unlink(_pidfile(args.port))
    except OSError:
        pass

    child = subprocess.Popen(
        [sys.executable, os.path.abspath(__file__), "_hold", "--port", args.port],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )

    path = _pidfile(args.port)
    for _ in range(30):  # 最多等 3s
        time.sleep(0.1)
        pid = _read_pid(path)
        if pid and _alive(pid):
            print("power off (holder pid {})".format(pid))
            return 0
        if child.poll() is not None:
            break

    print("ERROR: failed to assert break on {}".format(args.port), file=sys.stderr)
    return 1


def cmd_on(args):
    path = _pidfile(args.port)
    pid = _read_pid(path)
    if pid and _alive(pid):
        os.kill(pid, signal.SIGTERM)
        for _ in range(30):  # 最多等 3s
            time.sleep(0.1)
            if not _alive(pid):
                break
        else:
            os.kill(pid, signal.SIGKILL)
            time.sleep(0.2)
        try:
            os.unlink(path)
        except OSError:
            pass

    # 没有 holder 时也再明确释放一次 break（幂等；串口本来空闲高电平）。
    try:
        s = _open(args.port)
        _release_break(s)
        s.close()
    except Exception as e:
        print("WARN: {}: {}".format(args.port, e), file=sys.stderr)

    print("power on")
    if args.wait:
        _wait_carrier(args.iface, args.wait)
    return 0


def cmd_cycle(args):
    s = _open(args.port)
    try:
        _assert_break(s)
        print("power off ({}s)...".format(args.hold))
        time.sleep(args.hold)
    finally:
        try:
            _release_break(s)
        finally:
            s.close()
    print("power on")
    if args.wait:
        _wait_carrier(args.iface, args.wait)
    return 0


def _wait_carrier(iface, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if _carrier(iface):
            print("link up after {:.1f}s".format(time.time() - t0))
            return True
        time.sleep(0.2)
    print("WARN: {} carrier still down after {}s".format(iface, timeout), file=sys.stderr)
    return False


def cmd_status(args):
    path = _pidfile(args.port)
    pid = _read_pid(path)
    if pid and _alive(pid):
        state = "off (break held by pid {})".format(pid)
    else:
        state = "on (TX idle high)"
    carrier = _carrier(args.iface)
    if carrier is not None:
        state += ", carrier={}".format("up" if carrier else "down")
    print(state)
    return 0


def main():
    ap = argparse.ArgumentParser(description="RK3588 power control over CH340 TX break")
    ap.add_argument("--port", default=os.environ.get("RK3588_POWER_PORT", DEFAULT_PORT))
    ap.add_argument("--iface", default=os.environ.get("RK3588_IFACE", DEFAULT_IFACE))
    sub = ap.add_subparsers(dest="cmd", required=True)

    # 内部命令：保持 break 的常驻进程
    hold = sub.add_parser("_hold")
    hold.add_argument("--port", default=DEFAULT_PORT)
    hold.set_defaults(func=None)

    p_on = sub.add_parser("on")
    p_on.add_argument("--wait", type=float, default=0)
    p_on.set_defaults(func=cmd_on)

    p_off = sub.add_parser("off")
    p_off.set_defaults(func=cmd_off)

    p_cycle = sub.add_parser("cycle")
    p_cycle.add_argument("--hold", type=float, default=1.5)
    p_cycle.add_argument("--wait", type=float, default=0)
    p_cycle.set_defaults(func=cmd_cycle)

    p_status = sub.add_parser("status")
    p_status.set_defaults(func=cmd_status)

    args = ap.parse_args()

    if args.cmd == "_hold":
        _holder_main(args.port)
        return 0

    return args.func(args) or 0


if __name__ == "__main__":
    sys.exit(main())
