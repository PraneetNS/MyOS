"""Check AgentDojo runtime dependencies inside the MyOS CPython image."""
import importlib.util
import sys

MODULES = (
    "agentdojo", "openai", "pydantic", "pydantic_core", "docstring_parser",
    "tenacity", "langchain", "typing_extensions", "anthropic", "cohere",
    "yaml", "click", "deepdiff", "rich", "dotenv", "google.genai", "pip",
)

print(f"DOJO_PROBE python={sys.version.split()[0]} platform={sys.platform}")
for module in MODULES:
    try:
        available = importlib.util.find_spec(module) is not None
    except ModuleNotFoundError:
        available = False
    print(f"DOJO_PROBE module={module} available={available}")
print("DOJO_PROBE_DONE")
