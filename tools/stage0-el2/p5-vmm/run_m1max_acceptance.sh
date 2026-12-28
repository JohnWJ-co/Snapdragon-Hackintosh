#!/usr/bin/env bash
# Runs the full N3 Docker + buildx acceptance suite on M1 Max strictly inside $TMP.
# Never touches ~/.docker or any pre-existing directory.
set -uo pipefail

T="${1:-}"
if [ -z "$T" ] || [ ! -x "$T/x1e-docker-vmm" ]; then
    echo "usage: $0 /tmp/x1e-p5.XXXXXX" >&2
    exit 2
fi

export PATH="$T/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export DOCKER_CONFIG="$T/docker-config"
export DOCKER_HOST="unix://$T/docker.sock"
SOCK="$T/docker.sock"
SHARE="$T/share"
DISK="$T/docker-data.img"
VMM_LOG="$T/vmm.log"
VMM_PID=""

start_vmm() {
    "$T/x1e-docker-vmm" \
        --kernel "$T/Image.gz" \
        --initrd "$T/initrd-p5.gz" \
        --disk "$DISK" \
        --share "$SHARE" \
        --sock "$SOCK" \
        --cpus 2 --mem 2048 >"$VMM_LOG" 2>&1 &
    VMM_PID=$!
    echo "[acc] started x1e-docker-vmm pid=$VMM_PID"
    for i in $(seq 1 120); do
        if ! kill -0 "$VMM_PID" 2>/dev/null; then
            echo "[acc] ERROR: vmm exited early! tail of vmm.log:"
            tail -n 60 "$VMM_LOG"
            return 1
        fi
        if [ -S "$SOCK" ] && grep -q "P5 GUEST READY" "$VMM_LOG" 2>/dev/null; then
            echo "[acc] guest ready after $((i/2))s"
            return 0
        fi
        sleep 0.5
    done
    echo "[acc] ERROR: timed out waiting for P5 GUEST READY"
    tail -n 60 "$VMM_LOG"
    return 1
}

stop_vmm_graceful() {
    if [ -n "$VMM_PID" ] && kill -0 "$VMM_PID" 2>/dev/null; then
        kill -TERM "$VMM_PID" 2>/dev/null || true
        for i in $(seq 1 60); do
            kill -0 "$VMM_PID" 2>/dev/null || break
            sleep 0.5
        done
        if kill -0 "$VMM_PID" 2>/dev/null; then
            kill -KILL "$VMM_PID" 2>/dev/null || true
            wait "$VMM_PID" 2>/dev/null || true
        fi
    fi
    VMM_PID=""
}

wait_docker() {
    for i in $(seq 1 40); do
        if docker version >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.5
    done
    echo "[acc] ERROR: docker version failed"
    docker version 2>&1 || true
    return 1
}

cleanup() {
    stop_vmm_graceful
}
trap cleanup EXIT

echo "=== 0. BOOT VMM ==="
start_vmm || exit 1
wait_docker || exit 1

echo "=== 1. SOCKET PERMISSIONS & NO TCP 2375 ==="
stat -f "mode=%Lp uid=%u gid=%g path=%N" "$SOCK"
lsof -nP -iTCP:2375 -sTCP:LISTEN 2>/dev/null || echo "ok: nothing listening on TCP 2375"

echo "=== 2. DOCKER & BUILDX VERSION ==="
docker version
docker buildx version

echo "=== 3. RUN --RM HELLO-WORLD ==="
docker run --rm hello-world

echo "=== 4. PULL ALPINE:3.21 ==="
docker pull alpine:3.21

echo "=== 5. BUILD & BUILDX BUILD ==="
mkdir -p "$T/ctx"
printf 'hello buildx\n' > "$T/ctx/data.txt"
cat > "$T/ctx/Dockerfile" << 'EOF'
FROM alpine:3.21
COPY data.txt /data.txt
RUN cat /data.txt > /built.txt && echo "layer2" >> /built.txt
CMD ["cat", "/built.txt"]
EOF
docker build -t p5test:classic "$T/ctx"
docker run --rm p5test:classic
docker buildx build --load -t p5test:bx "$T/ctx"
docker run --rm p5test:bx

echo "=== 6. DOCKER CP ROUND-TRIP ==="
dd if=/dev/urandom of="$T/cp-in.bin" bs=1024 count=256 2>/dev/null
IN_SUM=$(shasum -a 256 "$T/cp-in.bin" | awk '{print $1}')
docker create --name cptst alpine:3.21 sleep 1 >/dev/null
docker cp "$T/cp-in.bin" cptst:/tmp/cp.bin
docker cp cptst:/tmp/cp.bin "$T/cp-out.bin"
OUT_SUM=$(shasum -a 256 "$T/cp-out.bin" | awk '{print $1}')
docker rm -f cptst >/dev/null
echo "cp in=$IN_SUM out=$OUT_SUM"
[ "$IN_SUM" = "$OUT_SUM" ] && echo "ok: docker cp exact match" || echo "FAIL: docker cp mismatch"

echo "=== 7. DOCKER EXEC -IT (PTY + RESIZE) ==="
python3 - "$T/bin/docker" "$DOCKER_HOST" "$DOCKER_CONFIG" << 'PY'
import os, pty, select, subprocess, time, fcntl, termios, struct
docker, host, cfg = __import__('sys').argv[1:4]
env = dict(os.environ, DOCKER_HOST=host, DOCKER_CONFIG=cfg)
subprocess.run([docker, "rm", "-f", "ptytst"], env=env, stderr=subprocess.DEVNULL)
subprocess.run([docker, "run", "-d", "--name", "ptytst", "alpine:3.21", "sleep", "30"], env=env, check=True)
m, s = pty.openpty()
fcntl.ioctl(s, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
p = subprocess.Popen([docker, "exec", "-it", "ptytst", "sh"], stdin=s, stdout=s, stderr=s, env=env, close_fds=True)
os.close(s)
time.sleep(0.5)
os.write(m, b"stty size; echo PTY_OK_MARKER\nexit\n")
out = b""
deadline = time.time() + 10
while time.time() < deadline:
    r, _, _ = select.select([m], [], [], 0.2)
    if r:
        try:
            chunk = os.read(m, 4096)
            if not chunk: break
            out += chunk
        except OSError:
            break
    if p.poll() is not None and not r:
        break
p.wait(timeout=5)
os.close(m)
subprocess.run([docker, "rm", "-f", "ptytst"], env=env, stdout=subprocess.DEVNULL)
txt = out.decode("utf-8", errors="replace")
print(txt)
assert "PTY_OK_MARKER" in txt, "missing PTY_OK_MARKER"
print("ok: docker exec -it PTY passed")
PY

echo "=== 8. DOCKER LOGS -F & DISCONNECT ==="
docker rm -f logtst 2>/dev/null || true
docker run -d --name logtst alpine:3.21 sh -c 'for i in 1 2 3 4 5; do echo "tick-$i"; sleep 0.3; done; sleep 10' >/dev/null
docker logs -f logtst > "$T/logs-f.out" 2>&1 &
LPID=$!
sleep 2.2
kill "$LPID" 2>/dev/null || true
wait "$LPID" 2>/dev/null || true
cat "$T/logs-f.out"
docker rm -f logtst >/dev/null

echo "=== 9. PORT FORWARD -p 18080:8080 (127.0.0.1 ONLY & RELEASE) ==="
docker rm -f porttst 2>/dev/null || true
docker run -d --name porttst -p 18080:8080 alpine:3.21 sh -c 'while true; do printf "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nP5_OK\n" | nc -l -p 8080; done' >/dev/null
sleep 2
lsof -nP -iTCP:18080 -sTCP:LISTEN || true
curl -sS --max-time 5 http://127.0.0.1:18080/ || echo "FAIL: portfwd curl failed"
docker rm -f porttst >/dev/null
sleep 1
if lsof -nP -iTCP:18080 -sTCP:LISTEN >/dev/null 2>&1; then
    echo "FAIL: port 18080 still bound after container rm"
else
    echo "ok: port 18080 released immediately"
fi

echo "=== 10. -V BIDIRECTIONAL CONSISTENCY & ESCAPE REFUSAL ==="
dd if=/dev/urandom of="$SHARE/host4m.bin" bs=1048576 count=4 2>/dev/null
ln -sf host4m.bin "$SHARE/host4m.link"
H4M=$(shasum -a 256 "$SHARE/host4m.bin" | awk '{print $1}')
G4M=$(docker run --rm -v "$SHARE:/data" alpine:3.21 sh -c 'sha256sum /data/host4m.bin && echo guest_write > /data/from_guest.txt' | head -n 1 | awk '{print $1}')
echo "4MiB host=$H4M guest=$G4M"
[ "$H4M" = "$G4M" ] && [ "$(cat "$SHARE/from_guest.txt")" = "guest_write" ] && echo "ok: -v bidirectional 4MiB match" || echo "FAIL: -v mismatch"
echo "-- testing -v /etc:/x (MUST FAIL) --"
if docker run --rm -v /etc:/x alpine:3.21 ls /x 2>&1; then echo "FAIL: /etc mount was allowed!"; else echo "ok: /etc mount refused"; fi
echo "-- testing -v /:/x (MUST FAIL) --"
if docker run --rm -v /:/x alpine:3.21 ls /x 2>&1; then echo "FAIL: / mount was allowed!"; else echo "ok: / mount refused"; fi

echo "=== 11. NAMED VOLUME & GRACEFUL RESTART PERSISTENCE ==="
docker volume create p5vol >/dev/null
docker run --rm -v p5vol:/v alpine:3.21 sh -c 'echo "PERSIST_OK_12345" > /v/check.txt && sync'
stop_vmm_graceful
mv "$VMM_LOG" "$T/vmm-boot1.log"
start_vmm || exit 1
wait_docker || exit 1
docker images
VOL_OUT=$(docker run --rm -v p5vol:/v alpine:3.21 cat /v/check.txt)
echo "after graceful restart vol=$VOL_OUT"
[ "$VOL_OUT" = "PERSIST_OK_12345" ] && echo "ok: persistence survived graceful restart" || echo "FAIL: persistence lost"

echo "=== 12. KILL -9 & DIRECT RESTART (STALE SOCKET CLEANUP) ==="
echo "killing vmm pid=$VMM_PID with SIGKILL..."
kill -9 "$VMM_PID" 2>/dev/null || true
wait "$VMM_PID" 2>/dev/null || true
VMM_PID=""
[ -S "$SOCK" ] && echo "ok: stale socket present before restart"
mv "$VMM_LOG" "$T/vmm-boot2.log"
start_vmm || exit 1
wait_docker || exit 1
VOL_OUT2=$(docker run --rm -v p5vol:/v alpine:3.21 cat /v/check.txt)
echo "after kill -9 restart vol=$VOL_OUT2"
[ "$VOL_OUT2" = "PERSIST_OK_12345" ] && echo "ok: kill -9 direct restart passed" || echo "FAIL: kill -9 data lost"

echo "=== 13. POWER-LOSS STYLE KILL DURING WRITE ==="
docker run --rm -v p5vol:/v alpine:3.21 sh -c 'dd if=/dev/urandom of=/v/pwr.bin bs=1024 count=512 2>/dev/null && sync'
kill -9 "$VMM_PID" 2>/dev/null || true
wait "$VMM_PID" 2>/dev/null || true
VMM_PID=""
echo "=== DONE ON M1 MAX (disk ready for e2fsck on Linux host) ==="
