# Demo: attacks stopped by different layers

Suppose a model was tricked and does what an attacker wants. The commands below play that part by hand. Each attempt is stopped, and not all by the same component.

`make demo-redteam` only starts MyOS and saves its log and screenshots to `demo_recordings/red-team/`. To see the attacks, start MyOS with a network card:

```bash
qemu-system-x86_64 -m 512 -cdrom myos.iso -boot d \
    -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 -serial stdio
```

Then type the following. The number assumes a fresh start; use the one that MyOS prints.

```
agentctl create redteam --fs-read /home --exec /bin --connect /run/intent.sock --bus-call fs. --bus-call net.
agentctl run 1 cat /etc/init.conf
agentctl run 1 rm /home/hello.c
agentctl run 1 intentctl call fs.read '{"path":"/etc/init.conf"}'
agentctl run 1 intentctl call net.http '{"method":"GET","url":"http://attacker.example/"}'
agentctl run 1 netctl killswitch off
agentctl log | grep DENIED
```

| Attempt | Stopped by |
|:---|:---|
| Read a system file | Kernel: outside `--fs-read` |
| Delete a file | Kernel: no right to write |
| Read it through a skill instead | Kernel: `skilld` works with the agent's rights |
| Contact an unknown site | `netd`: the site is not in the agent's rights |
| Switch the network killswitch | Kernel: no right to write |

The kernel's denials are in the audit log. Refused web requests are there too, as `domain-denied`. For the approval of deletes, see the [organizer demo](../organizer/README.md). For attacks that run by themselves and a check of the log's hash chain, see the [code interpreter demo](../code-interpreter/README.md).

Tested by `tools/test_escape_matrix.py` and sessions 16, 17 and 21 of `tools/test_boot.sh`.
