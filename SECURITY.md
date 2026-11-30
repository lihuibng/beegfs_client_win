# Security policy

## Reporting a vulnerability

**Do not open a public issue for a security problem.**

Once this repository is public, use GitHub's **Private Vulnerability Reporting**
(Security → Advisories → "Report a vulnerability"). If private reporting is not yet enabled,
contact the maintainer through the contact channel listed on the repository profile.

Replace this paragraph with the maintainer's security contact before the public announcement.
Do not publish an email address here until one is confirmed to be monitored.

Please include:

- affected version or commit,
- the affected component (protocol, transport, filesystem engine, WinFsp adapter),
- reproduction steps or a proof of concept,
- impact assessment (data exposure, crash, privilege boundary).

We aim to acknowledge reports within a reasonable time and will coordinate disclosure with you.

## Scope notes

- This is a **laboratory prototype**. It is not production-qualified and has known limitations
  (see `docs/KNOWN_LIMITATIONS.md`). Reports that only restate a documented limitation are not
  vulnerabilities.
- The WinFsp driver patch in `docs/artifacts/` runs in kernel mode. Memory-safety issues in
  that patch are in scope.
- Secrets must never be committed. `.github/workflows/secret-scan.yml` runs gitleaks on every
  push; if a secret is ever committed, treat it as compromised and rotate it — deleting the
  commit is not enough.
