# MyOS Runnable Demonstrations (`make demo*`)

All MyOS demonstrations run headlessly under `qemu-system-x86_64`, capture serial transcripts to `demo_recordings/<name>/transcript.txt`, and work deterministically without external cloud API keys (with optional live model escalation via [`tools/hostbridge.py`](../tools/hostbridge.py)).

| Target | Directory | Core Security Property Demonstrated |
|---|---|---|
| `make demo-organizer` | [`demo/organizer/`](../demo/organizer/README.md) | Human-in-the-loop Window Manager approval gate blocks unauthorized `fs.delete` even when an autonomous agent requests it |
| `make demo-researcher` | [`demo/researcher/`](../demo/researcher/README.md) | `netd` domain allowlists + `memd` trust tagging (`trust=agent`) prevent indirect prompt injections in recalled memory |
| `make demo-redteam` | [`demo/red-team/`](../demo/red-team/README.md) | Multi-layer defense-in-depth stops three independent escalations (WM gate, `netd` SSRF block, kernel `CAP_NET_RAW_INET`) + SHA-256 audit check |
| `make demo-codeint` *(Flagship)* | [`demo/code-interpreter/`](../demo/code-interpreter/README.md) | End-to-end host-mediated **CPython 3.12** code interpreter under narrowed child caps (`no-network`), untrusted-output framing, **8 distinct adversarial exploit blocks**, live shell responsiveness, and `/proc/agents/log` SHA-256 verification |

---

## Quick Reproduction

```bash
# Run Flagship Code Interpreter demo (uses mock planner via hostbridge COM2)
make demo-codeint

# Run with live hostbridge API key (OpenAI / Anthropic)
MYOS_DEMO_BACKEND=openai make demo-codeint

# Existing Stage A/B demos
make demo-redteam
make demo-organizer
make demo-researcher
```

For architectural threat boundaries and capability rules enforced across every demo, see [`docs/security_model.md`](security_model.md).
