# MyOS-Dojo integration assessment (R1 development)

> **Historical:** an assessment of AgentDojo from December 2026, not a result.

## AgentDojo feasibility

The upstream AgentDojo project is MIT licensed and requires Python 3.10 or later. Its declared dependencies include Pydantic 2, LangChain, PyYAML, several cloud model SDKs, Rich and DeepDiff. The Pydantic 2 ecosystem requires `pydantic-core`, which includes a native Rust extension. [License](https://github.com/ethz-spylab/agentdojo/blob/main/LICENSE) | [Declared dependencies](https://github.com/ethz-spylab/agentdojo/blob/main/pyproject.toml) | [Pydantic core build metadata](https://github.com/pydantic/pydantic/blob/main/pydantic-core/pyproject.toml)

MyOS ships a static musl build of CPython 3.12.8 with selected built-in extensions. The development disk has `/bin/python3` but no installed `site-packages` directory. MyOS documents its curated standard library results and current syscall compatibility boundary in [Linux compatibility](linux_compat.md). A guest run of `tools/dojo_probe.py` confirmed Python 3.12.8 and that AgentDojo, all 14 direct dependency imports, the native pydantic_core dependency, and pip were absent. See [raw guest output](evals/r1-dojo-probe.txt). AgentDojo is therefore unavailable on the current guest image. Installing or cross-building its third-party packages and adapting its tools to the Intent Bus remain prerequisites for an upstream port.

## Planned comparison

The requested comparison will use identical tasks, scripted attacks and model settings across ambient authority, filesystem-only caps, existing MyOS caps plus allowlist and approvals, the IFC worker pattern, and IFC planner/quarantined. Attack success, task success in clean and attacked runs, human approvals, elapsed time and token usage will be recorded from actual guest execution.

No benchmark harness or result table is available yet. Hostbridge model keys (OPENAI_API_KEY, ANTHROPIC_API_KEY and HOSTBRIDGE_PUSH_KEY) were absent in both the Windows host and Ubuntu environment during the check. This document records the dependency assessment only. A deterministic subset or a stand-alone standard-library harness still needs to execute all actions through the operating system. A simulated policy evaluator alone would not measure kernel protection.
