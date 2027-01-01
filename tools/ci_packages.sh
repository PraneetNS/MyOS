#!/bin/bash
# Install packages on a CI machine. A stalled mirror would otherwise use up the whole job:
# each try has a time limit, and the next one uses other servers.
# Usage: ci_packages.sh PACKAGE...
set -u
OPTS=(-o Acquire::Retries=3 -o Acquire::http::Timeout=20 -o Acquire::https::Timeout=20 -o DPkg::Lock::Timeout=60)
for try in 1 2 3; do
    # -k: apt may ignore the first signal while it waits for the network
    if sudo timeout -k 10 120 apt-get "${OPTS[@]}" update &&
       sudo timeout -k 10 240 apt-get "${OPTS[@]}" install -y --download-only "$@"; then
        # Everything is here now. Not limited: stopping dpkg half way would leave a broken system
        exec sudo apt-get "${OPTS[@]}" install -y "$@"
    fi
    echo "[packages] try $try failed or took too long"
    # GitHub's machines ask the mirror of Azure first. When that one is slow, a new try there does not help
    if grep -qs azure /etc/apt/apt-mirrors.txt && grep -qsv azure /etc/apt/apt-mirrors.txt; then
        sudo sed -i '/azure/d' /etc/apt/apt-mirrors.txt
        echo "[packages] without the Azure mirror from now on: $(tr '\n' ' ' < /etc/apt/apt-mirrors.txt)"
    fi
    sleep 5
done
echo "FAIL: the packages could not be downloaded"
exit 1
