#!/usr/bin/env python3
"""Long lists: the audit log is read without gaps while it grows, and FAT takes many similar long names."""

import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from kernel_vm import KernelVM  # noqa: E402

FILES = 1300
LOG = """busy() {
    i=0
    while [ $i -lt $1 ]; do
        /bin/tinybox confine -r / true
        i=$((i+1))
    done
}
busy 100
exec 3< /proc/agents/log
dd bs=1000 count=1 <&3 > /tmp/log 2> /dev/null
busy 30
cat <&3 >> /tmp/log
awk '{ split($2, a, "="); if (NR > 1 && a[2] != p + 1) print "GAP after", p, "then", a[2]; p = a[2] } END { print "LINES", NR }' /tmp/log
"""
NAMES = f"""mkdir /home/many
i=1000
while [ $i -lt {1000 + FILES} ]; do
    echo $i > /home/many/a-similar-long-name-$i.text || {{ echo CREATE-FAILED $i; break; }}
    i=$((i+1))
done
echo COUNT $(ls /home/many | wc -l)
echo READ $(cat /home/many/a-similar-long-name-1000.text /home/many/a-similar-long-name-{999 + FILES}.text)
sync
"""


def main():
    root = os.path.join(HERE, "..")
    subprocess.run(["make", "-C", root, "TINY=1", "build/tiny/tinybox.elf"], check=True, stdout=subprocess.DEVNULL)
    failed = []
    with tempfile.TemporaryDirectory() as tmp:
        files = {"/bin/tinybox": os.path.join(root, "build", "tiny", "tinybox.elf")}
        for name, text in (("log.sh", LOG), ("names.sh", NAMES)):
            with open(os.path.join(tmp, name), "w") as f:
                f.write(text)
            files["/home/" + name] = os.path.join(tmp, name)
        with KernelVM(files) as vm:
            out = vm.run("/bin/ash /home/log.sh", timeout=60)
            lines = re.search(r"LINES (\d+)", out)
            if not lines or int(lines.group(1)) < 250 or "GAP" in out:
                failed.append("audit log: " + " ".join(re.findall(r"GAP.*|LINES.*", out)))
            words = " ".join(f"w{i}" for i in range(50))
            for cmd, want in ((f"/usr/bin/echo {words}", words), (f"/usr/bin/echo RAN {words} x{words}", "too many words"),
                              ("/usr/bin/echo RAN " + "|" * 300, "command too long"), ("cat /home/nothing ; echo rc=$?", "rc=1")):
                out = vm.run(cmd).replace("\n", "")
                if want.replace("\n", "") not in out:
                    failed.append(f"shell: {cmd[:40]!r} gave {out[-200:]!r}")
            out = vm.run("/bin/ash /home/names.sh", timeout=90)
            for want in (f"COUNT {FILES + 2}", f"READ 1000 {999 + FILES}"):
                if want not in out:
                    failed.append(f"FAT: no {want!r}: " + " ".join(re.findall(r"CREATE-FAILED.*|COUNT.*|READ.*", out)))
            vm.poweroff()
            check = subprocess.run(["fsck.fat", "-n", vm.disk], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if check.returncode != 0:
                failed.append("fsck.fat: " + check.stdout[-800:])
    if failed:
        sys.exit("FAILED: " + "\n".join(failed))
    print("ALL LIST TESTS PASSED")


if __name__ == "__main__":
    main()
