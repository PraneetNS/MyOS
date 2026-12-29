# Demo: deleting a file needs your approval

An agent may change files in `/home`, but `fs.delete` still waits for a person. The agent cannot approve its own request.

`make demo-organizer` only starts MyOS and saves its log and screenshots to `demo_recordings/organizer/`. To see the approval, start MyOS with `make run` and type the commands below. No model is needed. The numbers assume a fresh start; use the ones that MyOS prints.

```
echo old > /home/old.txt
agentctl create organizer --fs-read /home --fs-write /home --exec /bin --connect /run/intent.sock --bus-call fs.
agentctl run 1 intentctl call fs.list '{"path":"/home"}'

agentctl run 1 intentctl call fs.delete '{"path":"/home/old.txt"}' &
intentctl approvals
agentctl run 1 intentctl approve 1
intentctl deny 1
cat /home/old.txt
```

What you see:

- `approvals` lists the waiting `fs.delete` call.
- The agent's own attempt fails: `Agents cannot resolve approvals`.
- After `deny`, the call ends with `Call denied by approval authority`, and the file is still there.

A request that nobody answers within 30 seconds is denied. On the desktop, the same question appears as a dialog of the window manager.

Tested by sessions 17, 19 and 31 of `tools/test_boot.sh`.
