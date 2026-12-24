#!/usr/bin/env python3
"""Generate GitHub Release notes including both direct main commits and PRs."""

import argparse
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path


COAUTHOR_RE = re.compile(r"^Co-authored-by:\s*(.+?)\s*<([^>]+)>\s*$", re.I | re.M)
PR_SUFFIX_RE = re.compile(r"\(#([0-9]+)\)\s*$")
BOT_RE = re.compile(r"\[bot\]$|^noreply@", re.I)


def run_git(*args):
	res = subprocess.run(["git", *args], capture_output=True, text=True)
	if res.returncode != 0:
		return None
	return res.stdout.strip()


def detect_version():
	version_h = Path("include/craft64/version.h").read_text(encoding="utf-8")
	m = re.search(r'^#define\s+C64_VERSION\s+"([^"]+)"', version_h, re.M)
	if not m:
		raise SystemExit("unable to parse C64_VERSION from include/craft64/version.h")
	return m.group(1)


def detect_calver():
	version_h = Path("include/craft64/version.h").read_text(encoding="utf-8")
	m = re.search(r'^#define\s+C64_CALVER\s+"([^"]+)"', version_h, re.M)
	return m.group(1) if m else ""


def detect_repo():
	env_repo = os.environ.get("GITHUB_REPOSITORY", "").strip()
	if env_repo:
		return env_repo
	url = run_git("remote", "get-url", "origin") or ""
	m = re.search(r"github\.com[:/]([^/]+/[^/.]+?)(?:\.git)?$", url)
	return m.group(1) if m else "Kingfish404/craft64"


def find_prev_tag(tag):
	ref = tag if run_git("rev-parse", "--verify", f"{tag}^{{commit}}") else "HEAD"
	parent = run_git("rev-parse", "--verify", f"{ref}^")
	if not parent:
		return None
	out = run_git("tag", "--merged", parent, "--sort=-v:refname", "v*")
	if not out:
		return None
	for candidate in out.splitlines():
		c = candidate.strip()
		if c and c != tag:
			return c
	return None


def github_get(url, token):
	headers = {
		"Accept": "application/vnd.github+json",
		"User-Agent": "craft64-release-notes",
	}
	if token:
		headers["Authorization"] = f"Bearer {token}"
	req = urllib.request.Request(url, headers=headers)
	try:
		with urllib.request.urlopen(req, timeout=15) as resp:
			return json.loads(resp.read().decode("utf-8"))
	except (urllib.error.URLError, TimeoutError, json.JSONDecodeError, OSError):
		return None


def fetch_github_metadata(repo, prev_tag, tag, commits, token):
	sha_login = {}
	email_login = {}
	sha_pr = {}
	if not token or not repo:
		return sha_login, email_login, sha_pr
	if prev_tag:
		cmp_url = f"https://api.github.com/repos/{repo}/compare/{prev_tag}...{tag}"
		data = github_get(cmp_url, token)
		items = (data.get("commits") or []) if isinstance(data, dict) else []
	else:
		commits_url = f"https://api.github.com/repos/{repo}/commits?sha={tag}&per_page=100"
		data = github_get(commits_url, token)
		items = data if isinstance(data, list) else []
	for item in items:
		sha = item.get("sha") or ""
		author = item.get("author") or {}
		login = author.get("login") or ""
		email = ((item.get("commit") or {}).get("author") or {}).get("email") or ""
		if sha and login:
			sha_login[sha] = login
		if email and login:
			email_login[email.lower()] = login
	pulls_url = f"https://api.github.com/repos/{repo}/pulls?state=closed&sort=updated&direction=desc&per_page=100"
	pulls = github_get(pulls_url, token)
	if isinstance(pulls, list):
		for pr in pulls:
			if not pr.get("merged_at"):
				continue
			num = pr.get("number")
			if not num:
				continue
			merge_sha = pr.get("merge_commit_sha") or ""
			if merge_sha:
				sha_pr[merge_sha] = num
			head_sha = (pr.get("head") or {}).get("sha") or ""
			if head_sha:
				sha_pr[head_sha] = num
	# Resolve rebase-merged PRs whose commit SHAs differ from head/merge SHAs.
	for c in commits[:50]:
		sha = c["sha"]
		if sha in sha_pr or PR_SUFFIX_RE.search(c["subject"]):
			continue
		pr_list = github_get(f"https://api.github.com/repos/{repo}/commits/{sha}/pulls", token)
		if isinstance(pr_list, list):
			for pr in pr_list:
				if pr.get("merged_at") and pr.get("number"):
					sha_pr[sha] = pr["number"]
					break
	return sha_login, email_login, sha_pr


def read_commits(prev_tag, tag):
	ref = tag if run_git("rev-parse", "--verify", f"{tag}^{{commit}}") else "HEAD"
	rev_range = f"{prev_tag}..{ref}" if prev_tag else ref
	raw = run_git("log", "--no-merges", "--reverse", "--format=%H%x1f%h%x1f%an%x1f%ae%x1f%s%x1f%b%x1e", rev_range)
	if not raw:
		return []
	commits = []
	for rec in raw.split("\x1e"):
		rec = rec.strip()
		if not rec:
			continue
		parts = rec.split("\x1f")
		if len(parts) < 5:
			continue
		sha, short_sha, name, email, subject = parts[:5]
		body = parts[5] if len(parts) > 5 else ""
		coauthors = []
		for m in COAUTHOR_RE.finditer(body):
			cname, cemail = m.group(1).strip(), m.group(2).strip()
			if not BOT_RE.search(cname) and not BOT_RE.search(cemail):
				coauthors.append((cname, cemail))
		commits.append({
			"sha": sha,
			"short": short_sha,
			"name": name.strip(),
			"email": email.strip(),
			"subject": subject.strip(),
			"coauthors": coauthors,
		})
	return commits


def prior_author_keys(prev_tag):
	if not prev_tag:
		return set(), set()
	raw = run_git("log", "--no-merges", "--format=%an%x1f%ae", prev_tag)
	names, emails = set(), set()
	if not raw:
		return names, emails
	for line in raw.splitlines():
		if "\x1f" not in line:
			continue
		name, email = line.split("\x1f", 1)
		names.add(name.strip().casefold())
		emails.add(email.strip().casefold())
	return names, emails


def author_label(sha, name, email, sha_login, email_login):
	login = sha_login.get(sha) or email_login.get(email.lower())
	if login:
		return f"@{login}"
	return name


def build_notes(version, calver, tag, prev_tag, repo, commits, sha_login, email_login, sha_pr, prior_names, prior_emails):
	heading = f"## craft64 {version} ({calver})" if calver else f"## craft64 {version}"
	lines = [
		heading,
		"",
		"Multi-architecture Linux release packages (`riscv64` JIT tiers, `x86_64`/`amd64`, and `aarch64`/`arm64`).",
		"",
		"### Artifacts",
		f"- **Debian / Ubuntu (RV64 JIT)**: `craft64_{version}_riscv64.deb` (RV64GC universal, e.g. C920/JH7110; JIT probes extensions at runtime), `craft64-rva22_{version}_riscv64.deb` (RVA22, e.g. K1/P550), `craft64-rva23_{version}_riscv64.deb` (RVA23, e.g. K3)",
		f"- **Debian / Ubuntu (x86-64 / AArch64)**: `craft64_{version}_amd64.deb` (x86-64 Linux with `binfmt_misc`), `craft64_{version}_arm64.deb` (AArch64 Linux; omits `binfmt_misc` to avoid intercepting native host ELFs)",
		f"- **Tarballs**: `craft64-{version}-{{rv64gc,rva22,rva23,x86_64,aarch64}}.tar.gz` (`make install` / `make install-binfmt`)",
		f"- **Source & checksums**: `craft64-{version}-src.tar.gz`, `SHA256SUMS`",
		"",
		"### Quick install",
		"```sh",
		"sha256sum --strict -c SHA256SUMS --ignore-missing",
		f"sudo apt install ./craft64_{version}_$(dpkg --print-architecture).deb",
		"craft64 binfmt status",
		"```",
	]

	if commits:
		lines.extend(["", "### What's Changed"])
		authored_counts = {}
		coauthored_counts = {}
		new_contribs = {}
		for c in commits:
			label = author_label(c["sha"], c["name"], c["email"], sha_login, email_login)
			authored_counts[label] = authored_counts.get(label, 0) + 1
			is_prior = (c["email"].casefold() in prior_emails) or (c["name"].casefold() in prior_names)
			if prev_tag and not is_prior and label not in new_contribs:
				new_contribs[label] = c
			for cname, cemail in c["coauthors"]:
				clabel = author_label("", cname, cemail, {}, email_login)
				if clabel != label:
					coauthored_counts[clabel] = coauthored_counts.get(clabel, 0) + 1

			pr_num = sha_pr.get(c["sha"])
			if not pr_num:
				m = PR_SUFFIX_RE.search(c["subject"])
				if m:
					pr_num = int(m.group(1))
			commit_link = f"[`{c['short']}`](https://github.com/{repo}/commit/{c['sha']})"
			if pr_num:
				pr_link = f"https://github.com/{repo}/pull/{pr_num}"
				lines.append(f"* {c['subject']} by {label} in {pr_link} ({commit_link})")
			else:
				lines.append(f"* {c['subject']} by {label} in {commit_link}")

		if new_contribs:
			lines.extend(["", "### New Contributors"])
			for label, c in new_contribs.items():
				pr_num = sha_pr.get(c["sha"])
				if pr_num:
					ref_link = f"https://github.com/{repo}/pull/{pr_num}"
				else:
					ref_link = f"[`{c['short']}`](https://github.com/{repo}/commit/{c['sha']})"
				lines.append(f"* {label} made their first contribution in {ref_link}")

		lines.extend(["", "### Contributors"])
		all_labels = set(authored_counts) | set(coauthored_counts)
		ordered = sorted(
			all_labels,
			key=lambda lbl: (-authored_counts.get(lbl, 0), -coauthored_counts.get(lbl, 0), lbl.casefold()),
		)
		for label in ordered:
			a = authored_counts.get(label, 0)
			co = coauthored_counts.get(label, 0)
			parts = []
			if a:
				parts.append(f"{a} {'commit' if a == 1 else 'commits'}")
			if co:
				parts.append(f"{co} co-authored")
			lines.append(f"* {label} ({', '.join(parts)})")

	if prev_tag:
		lines.extend([
			"",
			f"**Full Changelog**: https://github.com/{repo}/compare/{prev_tag}...{tag}",
		])
	lines.append("")
	return "\n".join(lines)


def main():
	parser = argparse.ArgumentParser(description="Generate CRaft64 GitHub Release notes")
	parser.add_argument("--version", default=None)
	parser.add_argument("--calver", default=None)
	parser.add_argument("--tag", default=None)
	parser.add_argument("--prev-tag", default=None)
	parser.add_argument("--repo", default=None)
	parser.add_argument("--no-api", action="store_true")
	parser.add_argument("--output", default=None)
	args = parser.parse_args()

	version = args.version or detect_version()
	calver = args.calver if args.calver is not None else detect_calver()
	tag = args.tag or f"v{version}"
	prev_tag = args.prev_tag if args.prev_tag is not None else find_prev_tag(tag)
	repo = args.repo or detect_repo()
	token = "" if args.no_api else (os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or "")

	commits = read_commits(prev_tag, tag)
	sha_login, email_login, sha_pr = fetch_github_metadata(repo, prev_tag, tag, commits, token)
	prior_names, prior_emails = prior_author_keys(prev_tag)
	notes = build_notes(version, calver, tag, prev_tag, repo, commits, sha_login, email_login, sha_pr, prior_names, prior_emails)

	if args.output:
		Path(args.output).write_text(notes, encoding="utf-8")
	else:
		sys.stdout.write(notes)


if __name__ == "__main__":
	main()
