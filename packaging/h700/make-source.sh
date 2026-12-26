#!/usr/bin/env bash
# Pack the committed sources, with the submodules that the libretro core needs, in one archive.
# The archive only depends on the commit. usage: make-source.sh [output folder]
set -euo pipefail
cd "$(dirname "$0")/../.."
out="$(mkdir -p "${1:-packaging/h700}" && cd "${1:-packaging/h700}" && pwd)"
commit="$(git rev-parse HEAD)"
name="flycast-h700-${commit:0:12}"
time="$(git show -s --format=%ct HEAD)"
[[ -z "$(git status --porcelain --untracked-files=no)" ]] || { echo "commit the changes first" >&2; exit 1; }
# Not used by the libretro core with OpenGL ES on Linux
skip=" core/deps/gamesdk core/deps/SDL core/deps/breakpad core/deps/oboe core/deps/Spout core/deps/Syphon core/deps/discord-rpc core/deps/freetype core/deps/googletest core/deps/libadrenotools "
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/$name"
git archive HEAD | tar -x -C "$tmp/$name"
git submodule status --recursive | awk '{print $2}' | while read -r path; do
  for s in $skip; do [[ "$path/" == "$s/"* ]] && continue 2; done
  mkdir -p "$tmp/$name/$path"
  git -C "$path" archive HEAD | tar -x -C "$tmp/$name/$path"
done
echo "$commit" >"$tmp/$name/COMMIT"
python3 - "$tmp" "$name" "$time" "$out/$name.tar.gz" <<'PY'
import gzip, os, sys, tarfile
root, name, time, out = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
def clean(t):
    t.uid = t.gid = 0; t.uname = t.gname = ""; t.mtime = time
    t.mode = 0o755 if t.isdir() or t.mode & 0o100 else 0o644
    return t
with open(out, "wb") as f, gzip.GzipFile("", "wb", 9, f, mtime=0) as z, tarfile.open(fileobj=z, mode="w", format=tarfile.GNU_FORMAT) as t:
    for d, dirs, files in os.walk(os.path.join(root, name)):
        dirs.sort()
        for n in sorted(files) + [x for x in dirs if os.path.islink(os.path.join(d, x))]:
            p = os.path.join(d, n); t.add(p, os.path.relpath(p, root), recursive=False, filter=clean)
PY
echo "$out/$name.tar.gz"
