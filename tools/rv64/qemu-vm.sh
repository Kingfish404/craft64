#!/usr/bin/env bash
# Manage a full-system qemu-system-riscv64 Ubuntu 24.04 RV64 desktop VM
# with host workspace 9p sharing, SSH forwarding, and VNC forwarding.
set -euo pipefail
REPO_ROOT=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)

VM_DIR=${RV64_VM_DIR:-$REPO_ROOT/build/rv64-vm}
BASE_IMG="$VM_DIR/noble-server-cloudimg-riscv64.img"
OVERLAY_IMG="$VM_DIR/vm.qcow2"
UBOOT_BIN="$VM_DIR/u-boot.bin"
SEED_ISO="$VM_DIR/seed.iso"
SSH_KEY="$VM_DIR/id_ed25519"
PID_FILE="$VM_DIR/qemu.pid"
LOG_FILE="$VM_DIR/console.log"
SSH_PORT=${RV64_VM_SSH_PORT:-2299}
VNC_PORT=${RV64_VM_VNC_PORT:-5911}
IMG_URL=${RV64_VM_IMG_URL:-https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-riscv64.img}

usage() {
    cat <<'EOF'
Usage: tools/rv64/qemu-vm.sh <command> [options]

Commands:
  setup              Download Ubuntu 24.04 riscv64 cloudimg + u-boot-qemu, create overlay + cloud-init seed
  start              Boot the RV64 VM in background (forwards SSH 127.0.0.1:2299 and VNC 127.0.0.1:5911)
  wait               Wait until SSH inside the VM is reachable
  ssh [CMD...]       Run a command or open an interactive shell in the VM
  provision-desktop  Install XFCE4, TigerVNC, Mesa, host-thunk libs, and craft64 .deb inside the VM
  stop               Gracefully shut down (or kill) the VM
  status             Show VM state, ports, and guest kernel/ISA
  console            Tail the serial console log

Start options:
  --tier gc|rva22|rva23  Guest RV64 CPU tier (default: rva23)
  --vlen 0|128|256       RVV 1.0 vector length (default: 256, or 0 for gc)
  --cpus N               vCPU count (default: 8)
  --mem SIZE             Guest RAM size (default: 12G)
  --ssh-port PORT        Host SSH forward port (default: 2299)
  --vnc-port PORT        Host VNC forward port -> guest 5901 (default: 5911)
  --gpu none|virtio|gl   QEMU GPU device (default: virtio)
EOF
}

resolve_cpu() {
    local tier=$1 vlen=$2
    case "$tier" in
        gc|rv64gc)
            if [[ $vlen != 0 ]]; then echo "rv64,v=true,vext_spec=v1.0,vlen=$vlen"; else echo "rv64"; fi ;;
        rva22)
            if [[ $vlen != 0 ]]; then echo "rv64,zba=true,zbb=true,zbs=true,v=true,vext_spec=v1.0,vlen=$vlen"
            else echo "rv64,zba=true,zbb=true,zbs=true"; fi ;;
        rva23)
            if [[ $vlen != 0 ]]; then echo "rv64,zba=true,zbb=true,zbs=true,zicond=true,v=true,vext_spec=v1.0,vlen=$vlen"
            else echo "rv64,zba=true,zbb=true,zbs=true,zicond=true"; fi ;;
        *) echo "qemu-vm.sh: unsupported --tier '$tier'" >&2; exit 2 ;;
    esac
}

ssh_opts() {
    printf '%s\n' \
        -i "$SSH_KEY" \
        -p "$SSH_PORT" \
        -o BatchMode=yes \
        -o StrictHostKeyChecking=no \
        -o UserKnownHostsFile=/dev/null \
        -o LogLevel=ERROR \
        -o ConnectTimeout=5
}

cmd_setup() {
    local force=0 disk_size="24G"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --force) force=1; shift ;;
            --disk-size) disk_size=$2; shift 2 ;;
            -h|--help) usage; exit 0 ;;
            *) echo "qemu-vm.sh setup: unknown option: $1" >&2; exit 2 ;;
        esac
    done

    for tool in qemu-system-riscv64 qemu-img cloud-localds curl ssh-keygen; do
        command -v "$tool" >/dev/null 2>&1 || { echo "qemu-vm.sh: missing required tool: $tool" >&2; exit 1; }
    done

    mkdir -p "$VM_DIR"

    # 1. Obtain u-boot.bin for qemu-riscv64_smode (host package or direct Ubuntu deb download).
    if [[ $force == 1 || ! -f "$UBOOT_BIN" ]]; then
        if [[ -f /usr/lib/u-boot/qemu-riscv64_smode/u-boot.bin ]]; then
            cp /usr/lib/u-boot/qemu-riscv64_smode/u-boot.bin "$UBOOT_BIN"
        else
            echo "Downloading u-boot-qemu (qemu-riscv64_smode/u-boot.bin) from Ubuntu archive..."
            local mirror=${UBUNTU_ARCHIVE_MIRROR:-http://archive.ubuntu.com/ubuntu}
            local tmpub
            tmpub=$(mktemp -d)
            python3 - "$mirror" "$tmpub" <<'PY'
import gzip, os, subprocess, sys
mirror, out = sys.argv[1:]
for suite in ("noble-updates", "noble"):
    idx = os.path.join(out, f"{suite}.gz")
    subprocess.run(["curl", "-fsSL", "--retry", "3", f"{mirror}/dists/{suite}/main/binary-amd64/Packages.gz", "-o", idx], check=True)
    with gzip.open(idx, "rt", encoding="utf-8", errors="replace") as f:
        cur = {}
        for line in f:
            if line == "\n":
                if cur.get("Package") == "u-boot-qemu" and "Filename" in cur:
                    deb = os.path.join(out, "u-boot-qemu.deb")
                    subprocess.run(["curl", "-fsSL", "--retry", "3", f"{mirror}/{cur['Filename']}", "-o", deb], check=True)
                    subprocess.run(["dpkg-deb", "-x", deb, os.path.join(out, "root")], check=True)
                    sys.exit(0)
                cur = {}
            elif ":" in line and not line[0].isspace():
                k, v = line.split(":", 1)
                cur[k.strip()] = v.strip()
sys.exit("u-boot-qemu package not found in archive index")
PY
            cp "$tmpub/root/usr/lib/u-boot/qemu-riscv64_smode/u-boot.bin" "$UBOOT_BIN"
            rm -rf -- "$tmpub"
        fi
    fi

    # 2. Download Ubuntu 24.04 riscv64 cloud image.
    if [[ ! -f "$BASE_IMG" ]]; then
        echo "Downloading Ubuntu 24.04 riscv64 cloud image..."
        curl -fL --retry 3 --progress-bar "$IMG_URL" -o "$BASE_IMG.part"
        mv "$BASE_IMG.part" "$BASE_IMG"
    fi

    # 3. Generate dedicated SSH key pair for passwordless automation.
    if [[ ! -f "$SSH_KEY" ]]; then
        ssh-keygen -t ed25519 -N "" -C "craft64-rv64-vm" -f "$SSH_KEY" >/dev/null
    fi
    local pubkey
    pubkey=$(cat "${SSH_KEY}.pub")

    # 4. Create copy-on-write qcow2 overlay.
    if [[ $force == 1 || ! -f "$OVERLAY_IMG" ]]; then
        rm -f "$OVERLAY_IMG"
        qemu-img create -f qcow2 -F qcow2 -b "$BASE_IMG" "$OVERLAY_IMG" "$disk_size" >/dev/null
    fi

    # 5. Create cloud-init seed ISO (user ubuntu, passwordless sudo, SSH key, 9p mount of /mnt/craft64).
    cat > "$VM_DIR/user-data" <<EOF
#cloud-config
hostname: craft64-rv64
manage_etc_hosts: true
users:
  - name: ubuntu
    groups: [sudo, video, render]
    shell: /bin/bash
    sudo: ALL=(ALL) NOPASSWD:ALL
    lock_passwd: false
    plain_text_passwd: ubuntu
    ssh_authorized_keys:
      - ${pubkey}
ssh_pwauth: true
mounts:
  - [craft64, /mnt/craft64, 9p, "trans=virtio,version=9p2000.L,msize=1048576,cache=loose,_netdev,nofail", "0", "0"]
runcmd:
  - mkdir -p /mnt/craft64
  - mount -a || true
EOF
    cat > "$VM_DIR/meta-data" <<'EOF'
instance-id: craft64-rv64-01
local-hostname: craft64-rv64
EOF
    cloud-localds "$SEED_ISO" "$VM_DIR/user-data" "$VM_DIR/meta-data"
    echo "RV64 VM prepared in $VM_DIR (overlay=$OVERLAY_IMG, size=$disk_size)"
}

cmd_start() {
    local tier="rva23" vlen="" cpus=8 mem="12G" gpu="virtio" fg=0
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --tier) tier=$2; shift 2 ;;
            --vlen) vlen=$2; shift 2 ;;
            --cpus) cpus=$2; shift 2 ;;
            --mem) mem=$2; shift 2 ;;
            --ssh-port) SSH_PORT=$2; shift 2 ;;
            --vnc-port) VNC_PORT=$2; shift 2 ;;
            --gpu) gpu=$2; shift 2 ;;
            --fg) fg=1; shift ;;
            -h|--help) usage; exit 0 ;;
            *) echo "qemu-vm.sh start: unknown option: $1" >&2; exit 2 ;;
        esac
    done
    if [[ -z $vlen ]]; then
        if [[ $tier == gc || $tier == rv64gc ]]; then vlen=0; else vlen=256; fi
    fi
    [[ -f "$OVERLAY_IMG" && -f "$UBOOT_BIN" && -f "$SEED_ISO" ]] || {
        echo "qemu-vm.sh: run 'tools/rv64/qemu-vm.sh setup' first" >&2
        exit 1
    }
    if [[ -f "$PID_FILE" ]] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null; then
        echo "RV64 VM is already running (pid $(cat "$PID_FILE"))"
        return 0
    fi

    local cpu
    cpu=$(resolve_cpu "$tier" "$vlen")
    local gpu_args=()
    case "$gpu" in
        none) ;;
        virtio) gpu_args=(-device virtio-gpu-pci) ;;
        gl) gpu_args=(-device virtio-gpu-gl-pci) ;;
        *) echo "qemu-vm.sh: invalid --gpu '$gpu' (use none|virtio|gl)" >&2; exit 2 ;;
    esac

    : > "$LOG_FILE"
    echo "$SSH_PORT" > "$VM_DIR/ssh.port"
    echo "$VNC_PORT" > "$VM_DIR/vnc.port"
    echo "$cpu" > "$VM_DIR/cpu"
    local qcmd=(
        qemu-system-riscv64
        -machine virt
        -cpu "$cpu"
        -smp "$cpus"
        -m "$mem"
        -bios default
        -kernel "$UBOOT_BIN"
        -drive "file=$OVERLAY_IMG,if=none,id=hd0,format=qcow2,cache=writeback"
        -device virtio-blk-device,drive=hd0
        -drive "file=$SEED_ISO,if=none,id=cd0,format=raw,readonly=on"
        -device virtio-blk-device,drive=cd0
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22,hostfwd=tcp:127.0.0.1:${VNC_PORT}-:5901"
        -device virtio-net-device,netdev=net0
        -fsdev "local,id=fs0,path=$REPO_ROOT,security_model=none"
        -device virtio-9p-device,fsdev=fs0,mount_tag=craft64
        -device virtio-rng-pci
        "${gpu_args[@]}"
        -nographic
        -serial "file:$LOG_FILE"
        -monitor none
    )
    if [[ $fg == 1 ]]; then
        echo $$ > "$PID_FILE"
        echo "Starting RV64 VM in foreground (pid=$$, cpu=$cpu, smp=$cpus, mem=$mem, ssh=127.0.0.1:$SSH_PORT, vnc=127.0.0.1:$VNC_PORT)"
        exec "${qcmd[@]}" </dev/null
    fi
    nohup "${qcmd[@]}" </dev/null >/dev/null 2>&1 &
    local pid=$!
    echo "$pid" > "$PID_FILE"
    echo "Started RV64 VM (pid=$pid, cpu=$cpu, smp=$cpus, mem=$mem, ssh=127.0.0.1:$SSH_PORT, vnc=127.0.0.1:$VNC_PORT)"
}

load_ports() {
    [[ -f "$VM_DIR/ssh.port" ]] && SSH_PORT=$(cat "$VM_DIR/ssh.port")
    [[ -f "$VM_DIR/vnc.port" ]] && VNC_PORT=$(cat "$VM_DIR/vnc.port")
}

cmd_wait() {
    local timeout=${1:-300}
    load_ports
    echo "Waiting for RV64 VM SSH on 127.0.0.1:$SSH_PORT (up to ${timeout}s)..."
    local start_ts
    start_ts=$(date +%s)
    while true; do
        if [[ -f "$PID_FILE" ]] && ! kill -0 "$(cat "$PID_FILE")" 2>/dev/null; then
            echo "RV64 VM exited prematurely; tail of $LOG_FILE:" >&2
            tail -n 30 "$LOG_FILE" >&2 || true
            exit 1
        fi
        # shellcheck disable=SC2046
        if ssh $(ssh_opts) ubuntu@127.0.0.1 "true" 2>/dev/null; then
            echo "RV64 VM SSH ready ($(( $(date +%s) - start_ts ))s)"
            return 0
        fi
        if (( $(date +%s) - start_ts >= timeout )); then
            echo "Timed out waiting for RV64 VM SSH; tail of $LOG_FILE:" >&2
            tail -n 30 "$LOG_FILE" >&2 || true
            exit 1
        fi
        sleep 3
    done
}

cmd_ssh() {
    load_ports
    # shellcheck disable=SC2046
    exec ssh $(ssh_opts) ubuntu@127.0.0.1 "$@"
}

cmd_provision_desktop() {
    load_ports
    local proxy_args=""
    if [[ -n ${http_proxy:-} ]]; then
        # Map host 127.0.0.1:<port> proxy to QEMU user-net gateway 10.0.2.2:<port>.
        local gp="${http_proxy/127.0.0.1/10.0.2.2}"
        gp="${gp/localhost/10.0.2.2}"
        proxy_args="export http_proxy='$gp' https_proxy='$gp' HTTP_PROXY='$gp' HTTPS_PROXY='$gp';"
    fi
    # shellcheck disable=SC2046
    ssh $(ssh_opts) ubuntu@127.0.0.1 bash -s <<REMOTE
set -euo pipefail
${proxy_args}
sudo mkdir -p /mnt/craft64
mountpoint -q /mnt/craft64 || sudo mount -t 9p -o trans=virtio,version=9p2000.L,msize=1048576,cache=loose craft64 /mnt/craft64
export DEBIAN_FRONTEND=noninteractive
sudo -E apt-get update -qq
sudo -E apt-get install -y --no-install-recommends -qq \
    xfce4 xfce4-terminal dbus-x11 tigervnc-standalone-server scrot \
    mesa-utils libegl1 libgles2 libgl1 libglx-mesa0 libegl-mesa0 \
    zlib1g libzstd1 liblz4-1 libbrotli1 liblzma5 libbz2-1.0 libwebp7 libxxhash0 libpixman-1-0 \
    binfmt-support
deb=\$(ls /mnt/craft64/build/package/craft64-rva23_*_riscv64.deb 2>/dev/null | head -n 1 || true)
if [[ -n \$deb ]]; then
    sudo dpkg -i "\$deb" || sudo -E apt-get install -f -y -qq
fi
mkdir -p ~/.vnc
cat > ~/.vnc/xstartup <<'XS'
#!/bin/sh
unset SESSION_MANAGER
unset DBUS_SESSION_BUS_ADDRESS
export XDG_SESSION_TYPE=x11
exec dbus-launch --exit-with-session startxfce4
XS
chmod +x ~/.vnc/xstartup
vncserver -kill :1 >/dev/null 2>&1 || true
Xvnc :1 -geometry 1440x900 -depth 24 -rfbport 5901 -localhost no -SecurityTypes None -AlwaysShared >/tmp/xvnc.log 2>&1 &
sleep 1
DISPLAY=:1 xfwm4 --compositor=off >/tmp/xfwm4.log 2>&1 &
echo "VM desktop provisioned; VNC listening on guest :1 (host 127.0.0.1:$VNC_PORT)"
uname -a
command -v craft64 && craft64 --version || true
REMOTE
}

cmd_stop() {
    load_ports
    if [[ -f "$PID_FILE" ]]; then
        local pid
        pid=$(cat "$PID_FILE")
        if kill -0 "$pid" 2>/dev/null; then
            # shellcheck disable=SC2046
            ssh $(ssh_opts) ubuntu@127.0.0.1 "sudo poweroff" 2>/dev/null || true
            for _ in $(seq 1 15); do
                kill -0 "$pid" 2>/dev/null || break
                sleep 1
            done
            kill "$pid" 2>/dev/null || true
        fi
        rm -f "$PID_FILE"
    fi
    echo "Stopped RV64 VM"
}

cmd_status() {
    load_ports
    if [[ -f "$PID_FILE" ]] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null; then
        echo "state=running pid=$(cat "$PID_FILE") cpu=$(cat "$VM_DIR/cpu" 2>/dev/null || echo unknown) ssh=127.0.0.1:$SSH_PORT vnc=127.0.0.1:$VNC_PORT"
    else
        echo "state=stopped"
    fi
}

cmd_console() {
    [[ -f "$LOG_FILE" ]] || { echo "No console log yet at $LOG_FILE" >&2; exit 1; }
    tail -n 60 "$LOG_FILE"
}

cmd=${1:-}
shift || true
case "$cmd" in
    setup) cmd_setup "$@" ;;
    start) cmd_start "$@" ;;
    wait) cmd_wait "$@" ;;
    ssh) cmd_ssh "$@" ;;
    provision-desktop) cmd_provision_desktop "$@" ;;
    stop) cmd_stop "$@" ;;
    status) cmd_status "$@" ;;
    console) cmd_console "$@" ;;
    -h|--help|"") usage ;;
    *) echo "qemu-vm.sh: unknown command '$cmd'" >&2; exit 2 ;;
esac
