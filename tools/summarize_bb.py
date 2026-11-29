with open('/tmp/bb_test_all.log') as f:
    lines = f.readlines()

passed = [l.strip() for l in lines if l.startswith('PASS:')]
failed = [l.strip() for l in lines if l.startswith('FAIL:')]
skipped = [l.strip() for l in lines if l.startswith('SKIPPED:') or l.startswith('UNTESTED:')]

print(f"PASSED : {len(passed)}")
print(f"FAILED : {len(failed)}")
print(f"SKIPPED: {len(skipped)}")
print("\nFAILURES:")
for fl in failed:
    print(f"  {fl}")
