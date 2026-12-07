#!/usr/bin/env python3
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vm_expect import VMSession, build_qemu_cmd

cmd = build_qemu_cmd(mem="512", net=True)
vm = VMSession(cmd, echo=True)


def run_cmd(command, expect_pattern=None, timeout=120):
    print(f"\n==========================================")
    print(f">>> RUNNING: {command}")
    print(f"==========================================")
    vm.run_cmd(command, expect=expect_pattern, timeout=timeout)
    return True


try:
    assert vm.wait_boot_ready(timeout=45), "FAILED TO BOOT TO SHELL"

    print("\n--- STAGE C DIRECT VERIFICATION ---")
    assert run_cmd(
        '/bin/python3 -c "import sys,json,re,math,struct,hashlib,itertools,collections,threading,subprocess,socket,tempfile,sqlite3; '
        'print(\'PY3_DIRECT_OK\', sys.version.split()[0], json.loads(\'{\\"a\\":42}\')[\'a\'])"',
        expect_pattern="PY3_DIRECT_OK 3.12.8 42",
        timeout=45,
    )
    assert run_cmd("/bin/gotest.elf all", expect_pattern="GO_ALL_TESTS_PASSED", timeout=45)
    assert run_cmd("/bin/gotest.elf timer", expect_pattern="GO_TICKER_5X10MS actual=", timeout=30)
    assert run_cmd("/bin/rusttest.elf", expect_pattern="RUST_ALL_TESTS_PASSED", timeout=45)
    assert run_cmd(
        "/bin/sqlite3 /tmp/s26.db \"CREATE TABLE t(x TEXT, y INT); INSERT INTO t VALUES('ok', 123); SELECT x,y FROM t;\"",
        expect_pattern="ok|123",
        timeout=30,
    )
    assert run_cmd(
        "/bin/busybox sh -c 'echo \"{\\\"name\\\":\\\"myos\\\",\\\"n\\\":10}\" | /bin/jq -r \".name + \\\":\\\" + ((.n*2)|tostring)\"'",
        expect_pattern="myos:20",
        timeout=30,
    )
    assert run_cmd(
        "/bin/busybox sh -c 'rm -rf /tmp/g26 && mkdir -p /tmp/g26 && cd /tmp/g26 && /bin/git init && "
        "/bin/git config user.name U && /bin/git config user.email u@m && echo v1 > f && "
        "/bin/git add f && /bin/git commit -m c1 && /bin/git branch b2 && echo v2 >> f && "
        "/bin/git diff && /bin/git log --oneline -n 1 && echo GIT26_OK'",
        expect_pattern="GIT26_OK",
        timeout=45,
    )
    assert run_cmd(
        "/bin/busybox sh -c 'cd /home/cproj && /bin/make clean && /bin/make && ./app'",
        expect_pattern="CPROJ_MAKE_TCC_OK val=42",
        timeout=45,
    )
    assert run_cmd(
        "/bin/busybox sh -c '/bin/tcc -static -DONE_SOURCE=1 -I/usr/src/tcc -I/usr/src/tcc/include "
        "/usr/src/tcc/tcc.c -o /tmp/tcc2.elf && /tmp/tcc2.elf -v && "
        "/tmp/tcc2.elf -static /home/cproj/main.c /home/cproj/mathutil.c -I/home/cproj -o /tmp/t2app.elf && "
        "/tmp/t2app.elf && echo TCC_STAGE2_OK'",
        expect_pattern="TCC_STAGE2_OK",
        timeout=90,
    )

    print("\n--- STAGE C AGENT SANDBOX (profile=standard) ---")
    assert run_cmd(
        "/bin/busybox sh -c 'agentctl create std_c --profile standard --exec /bin/ --exec /lib/ --exec /home/cproj/ "
        "--fs-read /bin/ --fs-read /usr/ --fs-read /lib/ --fs-read /tmp/ --fs-read /etc/ "
        "--fs-read /dev/ --fs-read /proc/ --fs-read /home/cproj "
        "--fs-write /tmp/ --fs-write /home/cproj --connect 127.0.0.1 --net-raw'",
        expect_pattern="Agent 1 created: std_c",
        timeout=20,
    )
    assert run_cmd(
        'agentctl run 1 /bin/python3 -c "import json,sqlite3,threading; print(\'AG_PY_OK\')"',
        expect_pattern="AG_PY_OK",
        timeout=45,
    )
    assert run_cmd("agentctl run 1 /bin/gotest.elf all", expect_pattern="GO_ALL_TESTS_PASSED", timeout=45)
    assert run_cmd("agentctl run 1 /bin/rusttest.elf", expect_pattern="RUST_ALL_TESTS_PASSED", timeout=45)
    assert run_cmd(
        'agentctl run 1 /bin/sqlite3 /tmp/ag_sq.db "CREATE TABLE u(v INT); INSERT INTO u VALUES(99); SELECT v FROM u;"',
        expect_pattern="99",
        timeout=30,
    )
    assert run_cmd(
        '/bin/busybox sh -c "echo \'{\\"stage\\":\\"c\\"}\' | agentctl run 1 /bin/jq -r .stage"',
        expect_pattern="c",
        timeout=30,
    )
    assert run_cmd(
        '/bin/busybox sh -c \'cat > /tmp/ag_git.sh <<EOF\n'
        'rm -rf /tmp/ag_git && mkdir -p /tmp/ag_git && cd /tmp/ag_git\n'
        '/bin/git init && /bin/git config user.name A && /bin/git config user.email a@b\n'
        'echo hi > a && /bin/git add a && /bin/git commit -m m1 && /bin/git log --oneline -n 1\n'
        'echo AG_GIT_OK\nEOF\n'
        'agentctl run 1 /bin/busybox sh /tmp/ag_git.sh\'',
        expect_pattern="AG_GIT_OK",
        timeout=45,
    )
    assert run_cmd(
        '/bin/busybox sh -c \'printf "cd /home/cproj && /bin/make clean && /bin/make && ./app\\n" > /tmp/ag_mk.sh && '
        'agentctl run 1 /bin/busybox sh /tmp/ag_mk.sh\'',
        expect_pattern="CPROJ_MAKE_TCC_OK val=42",
        timeout=45,
    )
    assert run_cmd(
        '''agentctl run 1 /bin/python3 -c 'import sys; exec("try:\\n open(sys.argv[1])\\nexcept PermissionError as e:\\n print(sys.argv[2], e.errno)")' /var/lib/random-seed AG_FS_DENY_OK''',
        expect_pattern="AG_FS_DENY_OK 13",
        timeout=45,
    )

    print("\n--- STAGE C AGENT SANDBOX (profile=no-network) ---")
    assert run_cmd(
        "/bin/busybox sh -c 'agentctl create nonet_c --profile no-network --exec /bin/ "
        "--fs-read /bin/ --fs-read /usr/ --fs-read /lib/ --fs-read /tmp/ --fs-read /etc/ "
        "--fs-read /dev/ --fs-read /proc/ --fs-write /tmp/ --connect 127.0.0.1 --net-raw'",
        expect_pattern="Agent 2 created: nonet_c",
        timeout=20,
    )
    assert run_cmd("agentctl run 2 /bin/gotest.elf fileio", expect_pattern="GO_FILEIO_OK", timeout=30)
    assert run_cmd(
        '''agentctl run 2 /bin/python3 -c 'import socket,sys; exec("try:\\n socket.socket()\\nexcept PermissionError as e:\\n print(sys.argv[1], e.errno)")' NONET_PY_DENY''',
        expect_pattern="NONET_PY_DENY 1",
        timeout=45,
    )
    assert run_cmd("agentctl run 2 /bin/gotest.elf netprobe", expect_pattern="GO_NET_ERR", timeout=30)
    assert run_cmd("agentctl run 2 /bin/rusttest.elf netprobe", expect_pattern="RUST_NET_ERR", timeout=30)

    assert run_cmd("cat /proc/agents/log", expect_pattern="DENIED", timeout=20)
    assert "/var/lib/random-seed" in vm.accum, "Audit log should record denied out-of-cap /var/lib/random-seed read"

    print("\n==========================================")
    print("SUCCESS: Session 26 (Stage C Ecosystem & Agent Sandboxes) PASSED!")
    print("==========================================")
    vm.poweroff(timeout=15)
finally:
    vm.close()
sys.exit(0)
