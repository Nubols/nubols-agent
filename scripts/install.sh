#!/bin/sh
# User-local Agent installation. Runtime state is never touched.
#
# By default the installer downloads a prebuilt, checksummed release archive.
# --from-source clones the Agent and compiles it instead. Both end in the same
# managed layout, so `nubols update`, --rollback and --uninstall work either way.
# `nubols update` runs this script (embedded in the binary) with the prefix of
# the running installation.
set -eu
fail() { printf 'nubols installer: %s\n' "$*" >&2; exit 1; }
prefix=${HOME:?HOME must be set}/.local
default_base=https://nubols.com/releases/agent
default_repo=https://github.com/nubols/nubols-agent.git
default_ref=main
base=
version=
repo=
ref=
method=
action=install
usage() {
    printf '%s\n' \
        'Usage: install.sh [--version VERSION] [--prefix PATH] [--non-interactive]' \
        '       install.sh --from-source [--ref BRANCH_OR_TAG] [--repo GIT_URL] [--prefix PATH]' \
        '       install.sh --check|--rollback|--uninstall [--prefix PATH]' \
        '' \
        '  (default)      Download a prebuilt release; nothing is compiled.' \
        '  --from-source  Clone and compile instead (needs git, make, a C++17 compiler,' \
        '                 libcurl and OpenSSL development files). Default ref: main.' \
        '  --prebuilt     Switch a source installation back to prebuilt releases.' \
        '  --check        Report whether a newer version is available; change nothing.' \
        '  --base-url URL Release hosting (HTTPS; loopback HTTP is allowed for tests).' \
        '' \
        'Later runs reuse the method, release hosting and ref of the installation.'
}
while test "$#" -gt 0; do
    case "$1" in
        --prefix|--base-url|--version|--repo|--ref)
            test "$#" -ge 2 || fail "Missing value for $1"
            case "$1" in
                --prefix) prefix=$2 ;;
                --base-url) base=$2 ;;
                --version) version=$2 ;;
                --repo) repo=$2 ;;
                --ref) ref=$2 ;;
            esac
            shift 2 ;;
        --from-source) method=source; shift ;;
        --prebuilt) method=prebuilt; shift ;;
        --check) action=check; shift ;;
        --rollback) action=rollback; shift ;;
        --uninstall) action=uninstall; shift ;;
        --yes|--non-interactive) shift ;; # Installation never prompts or invokes sudo.
        -h|--help) usage; exit 0 ;;
        *) fail "Unknown option: $1" ;;
    esac
done
case "$(uname -s)" in
    Linux) platform=linux ;;
    Darwin) platform=darwin ;;
    *) fail "Unsupported operating system: $(uname -s)" ;;
esac
arch=$(uname -m)
case "$arch" in aarch64) arch=arm64 ;; amd64) arch=x86_64 ;; esac
case "$prefix" in /*) ;; *) fail 'Prefix must be absolute' ;; esac
test "$prefix" != / || fail 'Refusing root prefix'
test ! -L "$prefix" || fail 'Refusing a symlink prefix'
for utility in readlink mktemp tar awk cmp; do
    command -v "$utility" >/dev/null 2>&1 || fail "Required installer utility is missing: $utility"
done
if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | awk '{ print $1 }'; }
elif command -v shasum >/dev/null 2>&1; then
    sha256() { shasum -a 256 "$1" | awk '{ print $1 }'; }
else
    fail 'Required installer utility is missing: sha256sum'
fi
# GNU mv replaces a symlink atomically with -T; BSD mv needs -h to not follow it.
if mv --version >/dev/null 2>&1; then replace_link() { mv -Tf "$1" "$2"; }; else replace_link() { mv -fh "$1" "$2"; }; fi
mkdir -p "$prefix"
prefix=$(cd "$prefix" && pwd -P)
for path in "$prefix/bin" "$prefix/lib" "$prefix/lib/nubols" "$prefix/lib/.nubols-install.lock"; do
    test ! -L "$path" || fail "Refusing symlink destination: $path"
done
mkdir -p "$prefix/bin" "$prefix/lib"
store=$prefix/lib/nubols
launcher=$prefix/bin/nubols
link=../lib/nubols/current/nubols
stage=
child=
lock_directory=
cleanup() {
    if test -n "$child"; then kill -TERM "$child" 2>/dev/null || true; wait "$child" 2>/dev/null || true; fi
    if test -n "$stage"; then rm -rf -- "$stage"; fi
    rm -f -- "$store/.current.$$" "$store/.previous.$$"
    if test -n "$lock_directory"; then rmdir -- "$lock_directory" 2>/dev/null || true; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP
if command -v flock >/dev/null 2>&1; then
    exec 9>>"$prefix/lib/.nubols-install.lock"
    flock -x 9
else
    # macOS has no flock(1); an atomic mkdir serves as the lock.
    mkdir "$prefix/lib/.nubols-install.lock.d" 2>/dev/null ||
        fail "Another installation is running; if not, remove $prefix/lib/.nubols-install.lock.d"
    lock_directory=$prefix/lib/.nubols-install.lock.d
fi
if test -e "$launcher" || test -L "$launcher"; then
    test -L "$launcher" && test "$(readlink "$launcher")" = "$link" || fail "Unmanaged executable exists: $launcher; back it up first"
fi
if test -e "$store"; then
    test -f "$store/INSTALLATION" && test ! -L "$store/INSTALLATION" && \
        test "$(cat "$store/INSTALLATION")" = nubols-managed-v1 || fail "Unmanaged installation directory: $store"
else
    test "$action" = install || fail 'No managed installation exists'
    mkdir "$store"
    printf 'nubols-managed-v1\n' > "$store/INSTALLATION"
fi
if test "$action" = uninstall; then
    rm -f -- "$launcher"
    rm -rf -- "$store"
    printf '%s\n' 'Nubols removed. Configuration, credentials and conversations were preserved.'
    exit 0
fi
valid_version() {
    case "$1" in *[!0-9A-Za-z.-]*) return 1 ;; esac
    printf '%s\n' "$1" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$'
}
current_target() {
    test -L "$store/$1" || return 1
    target=$(readlink "$store/$1")
    case "$target" in versions/*) ;; *) fail 'Invalid managed version pointer' ;; esac
    valid_version "${target#versions/}" || fail 'Invalid version pointer'
    test -d "$store/$target" && test ! -L "$store/$target" || fail 'Missing managed version'
    printf '%s\n' "$target"
}
activate() {
    ln -s "$1" "$store/.current.$$"
    replace_link "$store/.current.$$" "$store/current"
}
if test "$action" = rollback; then
    previous=$(current_target previous) || fail 'No previous version is available'
    old=$(current_target current) || fail 'No current version is available'
    "$store/$previous/nubols" --version >/dev/null || fail 'Previous version cannot run'
    activate "$previous"
    ln -s "$old" "$store/.previous.$$"
    replace_link "$store/.previous.$$" "$store/previous"
    printf 'Rolled back to %s\n' "${previous#versions/}"
    exit 0
fi
# Settings of the existing installation, reused when not given again.
setting() { if test -f "$store/$1" && test ! -L "$store/$1"; then cat "$store/$1"; fi; }
old=
if test -e "$store/current" || test -L "$store/current"; then
    old=$(current_target current) || fail 'Invalid current installation'
fi
test -n "$method" || method=$(setting install-method)
test -n "$method" || method=prebuilt
case "$method" in prebuilt|source) ;; *) fail 'Invalid installation method record' ;; esac
test -z "$version" || test "$method" = prebuilt || fail '--version selects a prebuilt release; add --prebuilt, or use --ref to build another branch or tag'
test "$action" = install || test -n "$old" || fail 'No managed installation exists'
installed=${old#versions/}
for utility in curl bash git; do
    command -v "$utility" >/dev/null 2>&1 || fail "Required utility is missing: $utility"
done
stage=$(mktemp -d "$store/.stage.XXXXXX")
# Long-running steps run in the background so an interrupt stops them too.
run() {
    "$@" 9>&- &
    child=$!
    if wait "$child"; then child=; else child=; return 1; fi
}
download() {
    run curl --fail --show-error --silent --location --max-time 120 --proto '=http,https' --proto-redir '=https' "$1" -o "$2"
}
# Only the default per-user prefix is added automatically; custom prefixes stay explicit.
configure_path() {
    case ":${PATH:-}:" in *:"$prefix/bin":*) return ;; esac
    if test "$prefix" != "$HOME/.local"; then
        printf 'Add %s/bin to PATH.\n' "$prefix"
        return
    fi
    path_line='case ":$PATH:" in *:"$HOME/.local/bin":*) ;; *) export PATH="$HOME/.local/bin:$PATH" ;; esac'
    append_path() {
        if test -f "$1" && grep -Fqx "$path_line" "$1"; then return; fi
        if ! printf '\n# Nubols user commands\n%s\n' "$path_line" >> "$1"; then
            printf 'Could not update %s; add ~/.local/bin to PATH manually.\n' "$1" >&2
        fi
    }
    case "${SHELL:-}" in
        */bash|bash)
            append_path "$HOME/.bashrc"
            if test -f "$HOME/.bash_profile"; then append_path "$HOME/.bash_profile"
            elif test -f "$HOME/.bash_login"; then append_path "$HOME/.bash_login"
            else append_path "$HOME/.profile"; fi
            ;;
        */zsh|zsh)
            zsh_dir=${ZDOTDIR:-$HOME}
            if test -d "$zsh_dir"; then
                append_path "$zsh_dir/.zprofile"
                append_path "$zsh_dir/.zshrc"
            else
                printf 'ZDOTDIR does not exist; add ~/.local/bin to PATH manually.\n' >&2
            fi
            ;;
        */sh|*/dash|sh|dash) append_path "$HOME/.profile" ;;
        *) printf 'Add ~/.local/bin to PATH in your shell configuration.\n' ;;
    esac
    printf 'Open a new terminal, or run: export PATH="$HOME/.local/bin:$PATH"\n'
}
finish() {
    # $1: the new version directory name. Activates it and records the settings.
    if test -n "$old" && test "$old" != "versions/$1"; then
        ln -s "$old" "$store/.previous.$$"
        replace_link "$store/.previous.$$" "$store/previous"
    fi
    activate "versions/$1"
    if test ! -L "$launcher"; then ln -s "$link" "$launcher"; fi
    printf '%s\n' "$method" > "$store/install-method"
    if test -n "$installed" && test "$installed" != "$1"; then
        printf 'Updated Nubols %s -> %s at %s\n' "$installed" "$1" "$launcher"
    else
        printf 'Installed Nubols %s at %s\n' "$1" "$launcher"
    fi
    configure_path
}
store_payload() {
    # $1: version directory name, $2: payload directory, $3: identity file name.
    mkdir -p "$store/versions"
    test ! -L "$store/versions" || fail 'Refusing symlink versions directory'
    if test -e "$store/versions/$1"; then
        test ! -L "$store/versions/$1" || fail 'Refusing symlink version directory'
        test -f "$store/versions/$1/$3" && \
            cmp "$2/$3" "$store/versions/$1/$3" >/dev/null || fail 'Version already exists with a different archive'
        if test "$3" = .archive-sha256; then
            cmp "$2/nubols" "$store/versions/$1/nubols" >/dev/null || fail 'Version already exists with different bytes'
        fi
    else
        mv "$2" "$store/versions/$1"
    fi
}

if test "$method" = source; then
    test -n "$repo" || repo=$(setting source-repo)
    test -n "$repo" || repo=$default_repo
    test -n "$ref" || ref=$(setting source-ref)
    test -n "$ref" || ref=$default_ref
    case "$ref" in -*|*[!0-9A-Za-z._/-]*) fail 'Invalid ref' ;; esac
    case "$repo" in -*) fail 'Invalid repository' ;; esac
    run git ls-remote --quiet -- "$repo" "refs/heads/$ref" "refs/tags/$ref" > "$stage/refs" ||
        fail "Cannot read $repo"
    # A peeled tag names the commit; otherwise the branch or tag itself does.
    revision=$(awk 'NR == 1 { first = $1 } $2 ~ /\^\{\}$/ { peeled = $1 } END { print (peeled != "" ? peeled : first) }' "$stage/refs")
    printf '%s\n' "$revision" | grep -Eq '^[0-9a-f]{40}$' || fail "No branch or tag named $ref in $repo"
    short=$(printf '%s' "$revision" | cut -c1-12)
    current_revision=
    if test -n "$old" && test -f "$store/$old/.source-revision"; then current_revision=$(cat "$store/$old/.source-revision"); fi
    if test "$action" = check; then
        if test "$current_revision" = "$revision"; then
            printf 'Nubols %s is up to date (%s at %s).\n' "$installed" "$ref" "$short"
        else
            printf 'Update available: %s -> %s at %s. Run: nubols update\n' "${installed:-none}" "$ref" "$short"
        fi
        exit 0
    fi
    if test "$current_revision" = "$revision"; then
        printf 'Nubols %s is already up to date (%s at %s).\n' "$installed" "$ref" "$short"
        exit 0
    fi
    command -v make >/dev/null 2>&1 || fail 'Building from source needs make'
    command -v c++ >/dev/null 2>&1 || command -v g++ >/dev/null 2>&1 || command -v clang++ >/dev/null 2>&1 || \
        fail 'Building from source needs a C++17 compiler (Debian/Ubuntu: sudo apt-get install build-essential libcurl4-openssl-dev libssl-dev zlib1g-dev; macOS: xcode-select --install and brew install openssl@3)'
    printf 'Downloading Nubols source (%s at %s)...\n' "$ref" "$short"
    run git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$ref" -- "$repo" "$stage/source" ||
        fail "Cannot clone $repo"
    revision=$(git -C "$stage/source" rev-parse HEAD)
    short=$(printf '%s' "$revision" | cut -c1-12)
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
    case "$jobs" in ''|*[!0-9]*) jobs=2 ;; esac
    printf 'Compiling with %s jobs; this takes a few minutes...\n' "$jobs"
    if ! run make -C "$stage/source" -j"$jobs" nubols > "$stage/build.log" 2>&1; then
        tail -n 25 "$stage/build.log" >&2
        fail 'Build failed. Missing libcurl or OpenSSL development files? See docs/installation.md, or install the prebuilt release without --from-source.'
    fi
    mkdir "$stage/payload"
    cp "$stage/source/nubols" "$stage/source/LICENSE" "$stage/source/THIRD_PARTY_NOTICES.md" "$stage/payload/"
    if test -d "$stage/source/licenses"; then cp -R "$stage/source/licenses" "$stage/payload/licenses"; fi
    "$stage/payload/nubols" --version > "$stage/version.json" || fail 'The compiled binary cannot run'
    reported=$(sed -n 's/^  "version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$stage/version.json")
    version=$reported-src.$short
    valid_version "$version" || fail 'The compiled binary reports an invalid version'
    printf '%s\n' "$revision" > "$stage/payload/.source-revision"
    store_payload "$version" "$stage/payload" .source-revision
    printf '%s\n' "$repo" > "$store/source-repo"
    printf '%s\n' "$ref" > "$store/source-ref"
    finish "$version"
    exit 0
fi

test -n "$base" || base=$(setting release-base)
test -n "$base" || base=$default_base
case "$base" in
    https://*) ;;
    http://127.0.0.1:*|http://localhost:*)
        authority=${base#http://}; authority=${authority%%/*}; port=${authority#*:}
        case "$port" in ''|*[!0-9]*) fail 'Invalid loopback release URL' ;; esac
        test "$port" -gt 0 && test "$port" -le 65535 || fail 'Invalid loopback port' ;;
    *) fail 'Release hosting must use HTTPS' ;;
esac
case "$platform-$arch" in
    linux-x86_64|darwin-arm64|darwin-x86_64) ;;
    *) fail "No prebuilt release for $platform $arch; install with --from-source" ;;
esac
archive=nubols-$platform-$arch.tar.gz
if test -z "$version"; then
    download "${base%/}/latest.txt" "$stage/latest" || fail "Cannot reach the release hosting at $base"
    version=$(cat "$stage/latest")
fi
valid_version "$version" || fail 'Invalid release version'
if test "$action" = check; then
    if test "$installed" = "$version"; then
        printf 'Nubols %s is up to date.\n' "$installed"
    else
        printf 'Update available: %s -> %s. Run: nubols update\n' "$installed" "$version"
    fi
    exit 0
fi
url=${base%/}/v$version
download "$url/SHA256SUMS" "$stage/SHA256SUMS" || fail "Release $version was not found at $base"
expected=$(awk -v name="$archive" '$2 == name { hash=$1; count++ } END { if(count!=1) exit 1; print hash }' "$stage/SHA256SUMS") ||
    fail "Release $version has no prebuilt archive for $platform $arch; install with --from-source"
printf '%s\n' "$expected" | grep -Eq '^[0-9a-f]{64}$' || fail 'Invalid release checksum'
if test "$old" = "versions/$version" && test -f "$store/$old/.archive-sha256" && \
        test "$(cat "$store/$old/.archive-sha256")" = "$expected"; then
    printf '%s\n' "$method" > "$store/install-method"
    printf '%s\n' "$base" > "$store/release-base"
    printf 'Nubols %s is already up to date.\n' "$version"
    exit 0
fi
download "$url/$archive" "$stage/$archive" || fail "Cannot download $archive"
test "$(sha256 "$stage/$archive")" = "$expected" || fail 'Downloaded archive checksum mismatch'
tar -tzf "$stage/$archive" > "$stage/entries"
if grep -Eq '(^/|(^|/)\.\.(/|$))' "$stage/entries"; then fail 'Unsafe archive path'; fi
tar -tvzf "$stage/$archive" > "$stage/types"
if grep -Ev '^[-d]' "$stage/types" >/dev/null; then fail 'Archive contains links or special files'; fi
mkdir "$stage/payload"
tar -xzf "$stage/$archive" --no-same-owner -C "$stage/payload"
test -f "$stage/payload/nubols" && test ! -L "$stage/payload/nubols" || fail 'Archive has no regular Agent binary'
if ! "$stage/payload/nubols" --version > "$stage/version.json" 2> "$stage/startup-error"; then
    cat "$stage/startup-error" >&2
    fail 'Binary cannot run; check the supported platform and libcurl/OpenSSL/C++ runtime packages'
fi
reported=$(sed -n 's/^  "version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$stage/version.json")
test "$reported" = "$version" || fail 'Archive version does not match requested release'
printf '%s\n' "$expected" > "$stage/payload/.archive-sha256"
store_payload "$version" "$stage/payload" .archive-sha256
printf '%s\n' "$base" > "$store/release-base"
finish "$version"
