import os
import sys
import unittest
from test import support

# Match `-u none`: disable external network/urlfetch/largefile resource tests.
support.use_resources = frozenset()

MODULES = [
    "test.test_json.test_decode",
    "test.test_json.test_encode_basestring_ascii",
    "test.test_json.test_dump",
    "test.test_json.test_fail",
    "test.test_json.test_float",
    "test.test_json.test_recursion",
    "test.test_re",
    "test.test_math",
    "test.test_struct",
    "test.test_hashlib",
    "test.test_itertools",
    "test.test_collections",
    "test.test_threading",
    "test.test_subprocess",
    "test.test_socket.BasicTCPTest",
    "test.test_socket.TCPCloserTest",
    "test.test_tempfile",
    "test.test_sqlite3.test_types",
    "test.test_sqlite3.test_backup",
    "test.test_sqlite3.test_factory",
    "test.test_os.FileTests",
    "test.test_os.StatAttributeTests",
    "test.test_os.EnvironTests",
    "test.test_os.MakedirTests",
    "test.test_os.WalkTests",
    "test.test_os.BlockingTests",
]

def _filter_suite(suite):
    out = unittest.TestSuite()
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            out.addTest(_filter_suite(item))
        else:
            if "test_walk_above_recursion_limit" in item.id():
                continue
            out.addTest(item)
    return out

def run_one(mod_name):
    loader = unittest.TestLoader()
    try:
        suite = _filter_suite(loader.loadTestsFromName(mod_name))
    except Exception as exc:
        print(f"MOD {mod_name}: LOAD_ERROR {type(exc).__name__}: {exc}", flush=True)
        return (0, 0, 1, 0)
    with open(os.devnull, "w") as devnull:
        runner = unittest.TextTestRunner(stream=devnull, verbosity=0)
        res = runner.run(suite)
    n_run = res.testsRun
    n_fail = len(res.failures)
    n_err = len(res.errors)
    n_skip = len(res.skipped)
    n_pass = max(0, n_run - n_fail - n_err - n_skip)
    print(f"MOD {mod_name}: run={n_run} pass={n_pass} fail={n_fail} err={n_err} skip={n_skip}", flush=True)
    for tc, tb in res.failures + res.errors:
        last_line = tb.strip().splitlines()[-1] if tb else ""
        print(f"  DETAIL {tc.id()}: {last_line[:160]}", flush=True)
    return (n_run, n_pass, n_fail + n_err, n_skip)

def main():
    targets = sys.argv[1:] if len(sys.argv) > 1 else MODULES
    tot = [0, 0, 0, 0]
    for m in targets:
        r, p, f, s = run_one(m)
        tot[0] += r
        tot[1] += p
        tot[2] += f
        tot[3] += s
    print(f"TOTAL run={tot[0]} pass={tot[1]} fail_or_err={tot[2]} skip={tot[3]}", flush=True)

if __name__ == "__main__":
    main()
