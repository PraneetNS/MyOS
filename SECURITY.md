# Security policy

MyOS is a research project, tested in QEMU. Do not use it to protect important data. The [security model](docs/security_model.md) describes what is protected, by what, and the known gaps.

## Supported versions

Fixes go into the `main` branch. Older releases do not get separate updates.

## Report a vulnerability

Please do not put details of an unfixed vulnerability in a public issue.

1. On GitHub, open the repository's **Security** tab and choose **Report a vulnerability**. Only the maintainers see the report.
2. If that button is missing, open an issue that says only that you have a security report, with no details. A maintainer will then arrange a private way to send it.

Helpful to include: the commit or release, the QEMU command, the steps or a test program, and what you expected to be blocked.

Examples of what we want to hear about:

- An agent reads, writes, runs or connects to something outside its rights
- An agent approves its own call, goes past a budget, or escapes the pause key
- An entry in the audit log can be changed without breaking the hash chain
- A program, a network packet or a damaged disk image crashes the kernel or takes it over

We aim to answer within 48 hours, and ask you to wait for a fix before you publish details.
