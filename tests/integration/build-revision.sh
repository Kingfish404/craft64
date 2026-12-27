#!/bin/sh
# Exercise the build probe without changing the checkout running the tests.
set -eu
probe=$(realpath "$(dirname "$0")/../../tools/lib/build-revision.sh")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
unset CRAFT64_BUILD_REVISION GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

expect() {
	actual=$(sh "$probe")
	if [ "$actual" != "$1" ]; then
		printf 'Build revision: expected "%s", got "%s"\n' "$1" "$actual" >&2
		exit 1
	fi
}

expect ''
CRAFT64_BUILD_REVISION='012345abcdef' expect '012345abcdef'
CRAFT64_BUILD_REVISION='012345abcdef*' expect '012345abcdef*'
for bad in '012345abcde' '012345abcdef**' '012345abcdeg'; do
	if CRAFT64_BUILD_REVISION=$bad sh "$probe" 2>/dev/null; then
		exit 1
	fi
done
command -v git >/dev/null 2>&1 || exit 0
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
git init -q --template=
expect ''
printf 'ignored\n' > .gitignore
git add .gitignore
git -c user.name=Test -c user.email=test@example.invalid commit -qm initial
id=$(git rev-parse HEAD | cut -c1-12)
touch ignored
expect "$id"
touch new
expect "$id*"
git add new
expect "$id*"
git -c user.name=Test -c user.email=test@example.invalid commit -qm second
id=$(git rev-parse HEAD | cut -c1-12)
expect "$id"
printf 'changed\n' >> .gitignore
expect "$id*"
printf 'ignored\n' > .gitignore
expect "$id"
CRAFT64_BUILD_REVISION='' expect ''
mkdir exported
cd exported
expect ''
