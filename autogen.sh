#!/bin/sh -e

# Public domain

case "$0" in
    */*)
	cd $(dirname $0)
	;;
esac

for arg in "$@"; do
    case "$arg" in
	--skip-submodules|-s)
	    skip_submodules=yes
	    ;;
	--internal-env)
	    internal_env=yes
	    ;;
	*)
	    echo usage: $0 [--skip-submodules] [--internal-env] >&2
	    exit 1
	    ;;
    esac
done

# --internal-env: a release may pin rs-soroban-env commits that are not public
# yet. Fetch each rs-soroban-env submodule from the public repo, and only for
# the ones that fail, fetch from internal-soroban-env instead (requires access
# to it). Submodules are pinned by hash, so the code is identical either way.
# The rewrite is passed with `git -c` and never saved to git config. Submodules
# fetched from internal get their push URL set to internal-soroban-env, so an
# accidental `git push` from them cannot publish unreleased commits.
fetch_soroban_submodules() {
    public_url=https://github.com/stellar/rs-soroban-env
    # No .git suffix: insteadOf rewrites a prefix, so a .gitmodules URL ending
    # in .git still ends up with exactly one.
    internal_url=git@github.com:stellar/internal-soroban-env
    git config -f .gitmodules --get-regexp '^submodule\..*\.url$' |
    while read key url; do
        case "$url" in
            "$public_url"|"$public_url".git) ;;
            *) continue ;;
        esac
        name=${key#submodule.}
        name=${name%.url}
        path=$(git config -f .gitmodules "submodule.$name.path")
        if GIT_TERMINAL_PROMPT=0 git submodule update --init -- "$path"; then
            continue
        fi
        echo "Fetching $path from internal-soroban-env" >&2
        git -c "url.$internal_url.insteadOf=$public_url" \
            submodule update --init -- "$path"
        git -C "$path" config remote.origin.pushurl "$internal_url"
    done
}

# NB: the DO_NOT_UPDATE_CONFIG_SCRIPTS variable is here to inform libsodium not
# to download a fresh config.sub and config.guess from git.savannah.gnu.org
# (which is sometimes offline).
#
# This variable was how you disable the update in libsodium up to version
# 1.0.18; but in master they have changed this, so on the next libsodium
# submodule bump we'll want to change the code here to the new interface
# (running `autogen.sh -b` in the libsodium directory)

case "${skip_submodules}" in
    0|no|false|"")
        git submodule sync
        if [ "${internal_env}" = yes ]; then
            fetch_soroban_submodules
        fi
        git submodule update --init
        git submodule foreach '
            autogen=$(find . -name autogen.sh)
            if [ -x "$autogen" ]; then
                cd $(dirname "$autogen")
                DO_NOT_UPDATE_CONFIG_SCRIPTS=1 ./autogen.sh
            fi
            '
    ;;
esac

./make-mks
touch AUTHORS ChangeLog
autoreconf -i
