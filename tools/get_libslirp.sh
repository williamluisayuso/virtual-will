#!/bin/sh
# Downloads libslirp and the libraries it needs from MSYS2 into third_party/.
# Nothing is installed: delete that folder to undo this. Run from Git Bash.
set -eu
cd "$(dirname "$0")/.."
msys=/c/msys64/usr/bin
keys=/c/msys64/usr/share/pacman/keyrings
mkdir -p third_party/packages third_party/ucrt64-pkgs
cd third_party/packages
# gpgv only reads binary keyrings, and MSYS2 ships its own as text.
mkdir -p gnupg
"$msys/gpg" --homedir gnupg --batch --yes -o msys2-keys.gpg --dearmor "$keys/msys2.gpg" 2>/dev/null
for p in libslirp-4.9.3-1 glib2-2.90.0-1 pcre2-10.48-3 libffi-3.8.0-1; do
    f=mingw-w64-ucrt-x86_64-$p-any.pkg.tar.zst
    # mirror.msys2.org redirects to a mirror; the signature check is what makes that safe.
    for x in "$f" "$f.sig"; do
        [ -s "$x" ] || curl -fsSL --proto '=https' --proto-redir '=https' -m 120 \
            -o "$x" "https://mirror.msys2.org/mingw/ucrt64/$x"
    done
    status=$("$msys/gpgv" --status-fd 1 --keyring ./msys2-keys.gpg "$f.sig" "$f" 2>/dev/null) || {
        echo "$f: bad signature, not using it" >&2; exit 1; }
    signer=$(echo "$status" | awk '$2=="VALIDSIG"{print $NF}')
    if [ -z "$signer" ] || grep -qi "$signer" "$keys/msys2-revoked"; then
        echo "$f: signing key is not trusted" >&2; exit 1
    fi
    echo "$f: signature OK ($signer)"
    /c/Windows/System32/tar.exe -xf "$f" -C ../ucrt64-pkgs
done
