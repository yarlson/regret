#!/bin/bash
# Build the REGRET film. usage: video/build.sh [check|proof|render|qa|all]
# bloodshot films must live inside a bloodshot checkout, so this copies them in and the MP4 out.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
pin=e2838ca33750468d1f1ffd0efd2f08c4b49289c0
bs=${BLOODSHOT_DIR:-$HOME/.cache/regret-video/bloodshot}
out=$here/out
if [ ! -d "$bs/.git" ]; then
    git init -q "$bs"
    git -C "$bs" fetch -q --depth 1 https://github.com/anomalyco/bloodshot "$pin"
    git -C "$bs" checkout -q FETCH_HEAD
fi
[ "$(git -C "$bs" rev-parse HEAD)" = "$pin" ] || { echo "$bs is not at $pin" >&2; exit 1; }
cd "$bs"
[ -d pkg ] && [ -d .toolchain ] || ./scripts/bloodshot setup
mkdir -p src/examples/flagship/regret assets/regret target "$out"
cp "$here"/film/*.blood src/examples/flagship/regret/
cp "$here"/fonts/*.ttf assets/regret/

check() { ./scripts/bloodshot verify regret; }
proof() {   # every rewound frame must equal its forward twin
    local pids=() r
    for r in "0 1000" "1000 2000" "2000 3000"; do
        set -- $r
        ./target/regret --render "target/proof_$1.mp4" --from "f$1" --to "f$2" --shutter-samples 1 \
            --frame-hashes --no-verify --set overlays=false > "target/proof_$1_$2.log" 2>&1 &
        pids+=($!)
    done
    for r in "${pids[@]}"; do wait "$r"; done
    python3 "$here/roundtrip.py" target/proof_0_1000.log target/proof_1000_2000.log target/proof_2000_3000.log
}
render() { ./target/regret --render target/regret.mp4 | tail -1; cp target/regret.mp4 "$out/regret.mp4"; }
qa() {      # flash safety on the delivered picture, and the audio gate; fails if either does
    rm -rf target/regret_qa_frames; mkdir target/regret_qa_frames
    ffmpeg -v error -i "$out/regret.mp4" -vf scale=480:-1 target/regret_qa_frames/f_%05d.png
    ./scripts/bloodshot qa --frames target/regret_qa_frames --fps 60 --audio target/regret.wav --strict-small-patch --json > "$out/qa.json" || true
    python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); p,a=d["picture"],d["audio"]
print("picture", p["passed"], "| audio", a["passed"], a["integrated_lufs"], "LUFS; failing:", [k for k,v in a["checks"].items() if not v])
sys.exit(not (p["passed"] and a["passed"]))' "$out/qa.json"
}
./scripts/bloodshot build regret
case "${1:-all}" in
    check|proof|render|qa) "$1" ;;
    all) check; proof; render; qa ;;
    *) echo "usage: build.sh [check|proof|render|qa|all]" >&2; exit 2 ;;
esac
