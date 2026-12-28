R='/root/swarm/agentic/'
p=R+'userland/include/standing.h'
s=open(p).read()
a=s.index('    else if (e % 86400 == 0) snprintf'); b=s.index('    else snprintf(out, cap, "every %u seconds"')
s=s[:a]+'''    else if (e == 86400 || e == 3600 || e == 60) snprintf(out, cap, "every %s", e == 86400 ? "day" : e == 3600 ? "hour" : "minute");
    else if (e % 86400 == 0) snprintf(out, cap, "every %u days", (unsigned)(e / 86400));
    else if (e % 3600 == 0) snprintf(out, cap, "every %u hours", (unsigned)(e / 3600));
    else if (e % 60 == 0) snprintf(out, cap, "every %u minutes", (unsigned)(e / 60));
'''+s[b:]
open(p,'w').write(s)
p=R+'tools/hwtest_agentic.py'
s=open(p).read()
i=s.index('def main():\n')
s=s[:i]+'''class Traffic:
    """What the model sees: which requests came when, and how many at the same time"""

    def __init__(self, hold):
        self.hold, self.now, self.most, self.order, self.lock = hold, 0, 0, [], threading.Lock()

    def script(self, step, last, body):
        tag = re.search(r"job-(\\w+)", json.dumps(body["messages"])).group(1)
        with self.lock:
            self.now += 1
            self.most = max(self.most, self.now)
            self.order.append(tag)
        time.sleep(self.hold)
        with self.lock:
            self.now -= 1
        return f"ANSWER-{tag}", []


def test_queue(g, model, traffic):
    def ask_model(agent, tag, wait=True, backend="host"):
        text = json.dumps({"messages": [{"role": "user", "content": f"job-{tag}"}], "backend": backend, "max_tokens": 50})
        who = f"agentctl run {agent} " if agent else ""
        return g.run(f"{who}/bin/intentctl.elf call model.complete '{text}'" + ("" if wait else " &"))

    def status():
        return json.loads(re.search(r'\\{"backends.*\\}', g.call(0, "model.status")).group(0))

    a, b, c, d = (g.agent(n, "--bus-call model.") for n in "abcd")
    person = g.agent("person", "--bus-call model.", "--principal assistant")
    traffic.hold = 12
    # One agent asks four times, then three others and a person ask once
    for i in range(4):
        ask_model(a, f"a{i}", wait=False)
    g.until("two at the bridge", lambda: traffic.now == 2)
    ask_model(b, "b0", wait=False)
    ask_model(c, "c0", wait=False)
    ask_model(d, "d0", wait=False)
    g.until("a third one goes out", lambda: "b0" in traffic.order)
    st = status()
    check(st["in_flight"] == 3 and st["queue_depth"] == 4 and st["waiting"]["normal"] == 4, f"status: {st}")
    t0 = time.monotonic()
    ask_model(person, "person", wait=False)
    g.until("the person is served at once", lambda: "person" in traffic.order, timeout=6)
    check(time.monotonic() - t0 < 8 * SLOW, "a person had to wait for other agents")
    check(traffic.now <= 4, "too many at the bridge")
    check("too many" in ask_model(a, "a4").lower(), "one agent may fill the queue")
    traffic.hold = 0.2
    g.until("all are served", lambda: len(traffic.order) == 8, timeout=40)
    order = traffic.order
    check(max(order.index("c0"), order.index("d0")) < min(order.index("a2"), order.index("a3")), f"not in turn: {order}")
    check(traffic.most == 4, f"{traffic.most} at the same time")
    g.until("the queue is empty", lambda: status()["in_flight"] == 0)

    # A caller cannot call itself urgent, and a helper is not a person
    boss = g.agent("boss", "--spawn", "--bus-call model.", "--principal x")
    out = g.run(f"agentctl run {boss} /bin/agentctl.elf create kid --principal assistant")
    check("created:" not in out, "a helper took the assistant's name")

    # Requests of callers that are gone are dropped, not paid for
    traffic.hold = 6
    for i in range(3):
        ask_model(a, f"g{i}", wait=False)
    g.until("two at the bridge", lambda: traffic.now == 2)
    g.run(f"agentctl kill {a}")
    g.until("the third is dropped", lambda: status()["queue_depth"] == 0)
    g.until("the bridge is idle", lambda: status()["in_flight"] == 0)
    check("g2" not in traffic.order, "a request of an ended agent went out")

    # A model that is stuck does not stop the daemon
    pids = [l.split()[0] for l in g.run("ps").splitlines() if "modeld.elf" in l]
    check(len(pids) == 2, f"modeld and its local model: {pids}")
    worker = max(pids, key=int)
    g.run(f"kill -STOP {worker}")
    ask_model(0, "local", wait=False, backend="local")
    time.sleep(1)
    t0 = time.monotonic()
    st = status()
    check(st["in_flight"] == 1 and time.monotonic() - t0 < 4 * SLOW, f"the daemon is stuck: {st}")
    check("ANSWER-free" in ask_model(b, "free"), "no answer while the local model is stuck")
    g.run(f"kill -CONT {worker}")
    g.until("the local model answers", lambda: status()["in_flight"] == 0)

    # A bridge that dies is noticed long before the 55 s timeout
    traffic.hold = 30
    os.kill(model.bridge.pid, signal.SIGSTOP)
    t0 = time.monotonic()
    out = g.run(f"agentctl run {b} /bin/agentrun.elf")
    ask_model(b, "dead", wait=False)
    g.until("the bridge is given up", lambda: not status()["backends"]["host"], timeout=30)
    check(time.monotonic() - t0 < 30 * SLOW, "too slow")
    os.kill(model.bridge.pid, signal.SIGCONT)
    g.until("the bridge is back", lambda: status()["backends"]["host"], timeout=20)


'''+s[i:]
s=s.replace('import re\nimport socket','import re\nimport signal\nimport socket')
s=s.replace('["undo", "teams", "standing"]','["undo", "teams", "standing", "queue"]')
s=s.replace('''    print(f"PASSED: agentic''','''    if "queue" in parts:
        traffic = Traffic(1)
        with Model({"job-": traffic.script}) as model, KernelVM(extra=model.qemu) as vm:
            test_queue(Guest(vm), model, traffic)
            check(not model.api.problems, f"the API rejected requests: {model.api.problems}")
            vm.poweroff()
    print(f"PASSED: agentic''')
s=s.replace('''    out = g.run(f"agentctl run {b} /bin/agentrun.elf")
    ask_model(b, "dead"''','''    ask_model(b, "dead"''')
open(p,'w').write(s)
