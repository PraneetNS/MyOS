# Demo: what an agent remembers stays untrusted

An agent can store notes, but it cannot pass them off as yours. They come back marked as untrusted, so that text it picked up somewhere does not turn into an instruction later.

`make demo-researcher` only starts MyOS and saves its log and screenshots to `demo_recordings/researcher/`. To see the marking, start MyOS with `make run` and type the commands below. No model is needed. The number assumes a fresh start; use the one that MyOS prints.

```
agentctl create researcher --exec /bin --connect /run/intent.sock --bus-call mem. --bus-call net. --mem-read priv --mem-write priv
agentctl run 1 intentctl call mem.put '{"text":"Release 2 is faster"}'
memctl search researcher release
agentctl run 1 intentctl call net.http '{"method":"GET","url":"http://example.com/"}'
```

What you see:

- The note has `"trust":"agent"` and `"untrusted":true`. Only you can change that, with `memctl mark-trusted`.
- The web request fails: `domain 'example.com' not allowed by CAP_NET_HTTP`. An agent reaches only the sites in its rights, and this one has none.

There is no `agentctl` option for allowed sites yet. A program sets them with `agent_create()`; `userland/nettest.c` shows how. Every answer from `net.http` is marked as untrusted too.

Tested by sessions 20 (memory) and 21 (network) of `tools/test_boot.sh`.
