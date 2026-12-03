#!/bin/bash
#
# One-time system setup of a dedicated Ubuntu 24.04 machine for puffin-bench (needs root).
# Only the steps that require root are here; building and installing puffin-bench is done
# afterwards, without root, by deploy.sh (same directory).
#
# Usage: sudo bash setup_root.sh [user]
#   user     account that builds puffin-bench and runs the services (default: the sudo caller)
#   PB_ROOT  install root (default /srv/puffin-bench): the binaries in <PB_ROOT>/bin, the data in <PB_ROOT>/data
#            (the installer's --rootpath), the home of the services in <PB_ROOT>/home
#   PB_BIN   the binaries and their configs, when not <PB_ROOT>/bin (the installer's --binpath)
#   PB_DATA  the data, when not <PB_ROOT>/data (the installer's --datapath)
#   PB_HOME  the home of the services, when not <PB_ROOT>/home
# The same variables are given to deploy.sh afterwards.
#
# It installs the system packages and Nix (multi-user), limits the ASLR entropy for old ASAN runtimes,
# creates the folders above (owned by that user), writes the systemd units of the four services (grouped by
# puffin-bench.target; a service only starts once deploy.sh has installed its binary) and the timers of the
# objectives tools of this checkout (on the data of PB_DATA), and the sudoers entries the scheduler needs to keep the
# other processes off the CPUs of its tasks. Safe to re-run.

set -euo pipefail

PB_USER="${1:-${SUDO_USER:-}}"
PB_ROOT="${PB_ROOT:-/srv/puffin-bench}"
PB_BIN="${PB_BIN:-${PB_ROOT}/bin}"
PB_DATA="${PB_DATA:-${PB_ROOT}/data}"
# the checkout of this script: its objectives tools are the ones the timers run
SRC="$( cd "$( dirname "$( realpath "${BASH_SOURCE[0]}" )" )/../../.." && pwd )"
NIX_BIN=/nix/var/nix/profiles/default/bin
SERVICES=( scheduler git_restapi publisher vis_comparator )

Step() { echo -e "\n==== $*"; }

[ "$( id -u )" -eq 0 ] || { echo "Run as root: sudo bash $0 [user]"; exit 1; }
[ -n "${PB_USER}" ] && [ "${PB_USER}" != "root" ] && id "${PB_USER}" > /dev/null 2>&1 ||
    { echo "Give an existing non-root user: sudo bash $0 <user>"; exit 1; }
# home directory of the services: the job scripts run login shells (executor.sh is "bash -l"), so the
# personal shell setup of the user (e.g. "exec zsh" in ~/.profile) must not apply; holds the cargo/rustup caches
PB_HOME="${PB_HOME:-${PB_ROOT}/home}"

Step "System packages"
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q build-essential cmake git libssl-dev xxd zip jq binutils util-linux curl ca-certificates xz-utils

Step "Nix (multi-user)"
# reuse an existing Nix (official installer in /nix/var/nix/profiles/default, or Ubuntu's nix-bin package)
EXISTING_NIX="$( command -v nix-shell || true )"
[ -z "${EXISTING_NIX}" ] && [ -x "${NIX_BIN}/nix-shell" ] && EXISTING_NIX="${NIX_BIN}/nix-shell"
if [ -n "${EXISTING_NIX}" ]; then
  echo "Nix already installed: ${EXISTING_NIX} ($( "${EXISTING_NIX}" --version ))"
else
  curl -fsSL https://nixos.org/nix/install -o /tmp/nix-install.sh
  sh /tmp/nix-install.sh --daemon --yes
fi
# systemctl cat fails for a unit that does not exist (list-unit-files may succeed with an empty list)
if systemctl cat nix-daemon.service > /dev/null 2>&1; then
  systemctl cat nix-daemon.socket > /dev/null 2>&1 && systemctl enable --now nix-daemon.socket
  systemctl enable --now nix-daemon.service
else
  echo "WARNING: no nix-daemon service (single-user Nix?): ${PB_USER} must be able to write to /nix"
fi
# Ubuntu's Nix packages restrict the daemon to the nix-users group
if getent group nix-users > /dev/null; then
  usermod -aG nix-users "${PB_USER}"
  echo "${PB_USER} added to nix-users"
fi

Step "ASLR entropy for ASAN"
# ASAN runtimes of LLVM < 18 (used by older tlspuffin commits, e.g. clang 14) crash at random at startup
# ("AddressSanitizer:DEADLYSIGNAL ... SEGV", "nested bug in the same thread") when the kernel uses more than
# 28 bits of mmap randomization, the default of recent Ubuntu kernels
echo 'vm.mmap_rnd_bits = 28' > /etc/sysctl.d/60-puffin-bench-asan.conf
sysctl -q -p /etc/sysctl.d/60-puffin-bench-asan.conf
echo "vm.mmap_rnd_bits = $( sysctl -n vm.mmap_rnd_bits )"

Step "Install folders ${PB_BIN}, ${PB_DATA}, ${PB_HOME} (owned by ${PB_USER})"
mkdir -p "${PB_BIN}" "${PB_DATA}" "${PB_HOME}"
chown -R "${PB_USER}:" "${PB_BIN}" "${PB_DATA}" "${PB_HOME}"

Step "systemd units (puffin-bench.target)"

read -r -d '' STOP_POST <<'UNIT' || true
ExecStopPost=-+/bin/sh -c 'for s in user.slice system.slice machine.slice; do systemctl set-property --runtime $$s AllowedCPUs=0-$$(( $$(nproc --all) - 1 )); done'
UNIT

cat > /etc/systemd/system/puffin-bench.target <<EOF
[Unit]
Description=puffin-bench services
Wants=$( printf 'puffin-%s.service ' "${SERVICES[@]}" )

[Install]
WantedBy=multi-user.target
EOF
for s in "${SERVICES[@]}"; do
  extra='';
  # the scheduler manages the CPU sets of its tasks in a delegated cgroup (see config.json cgroupPath)
  [ "${s}" == "scheduler" ] && {
    extra=$'Slice=-.slice\nDelegate=yes\n'"${STOP_POST}"
  }
  cat > "/etc/systemd/system/puffin-${s}.service" <<EOF
[Unit]
Description=puffin-bench ${s}
After=network-online.target nix-daemon.service
Wants=network-online.target
PartOf=puffin-bench.target
ConditionPathExists=${PB_BIN}/${s}

[Service]
User=${PB_USER}
WorkingDirectory=${PB_BIN}
ExecStart=${PB_BIN}/${s}
Environment=PATH=${NIX_BIN}:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
Environment=HOME=${PB_HOME}
Restart=always
${extra}

[Install]
WantedBy=puffin-bench.target
EOF
done

# the objectives tools (tlspuffin/scripts/tools of this checkout), as their cron lines were: on CPU 0, never given to
# the steps, at idle priority ("taskset -c 0 chrt -i 0 nice -n 19"); on the data of PB_DATA; a timer does not start
# its service while the previous run goes on; stopped with puffin-bench.target (e.g. while deploy.sh replaces files)
TOOLS="${SRC}/tlspuffin/scripts/tools"
for t in "live|objectives_live.sh|live objectives of the running tasks|5" \
         "report|objectives_report.sh --all|objectives reports of the finished tasks|10"; do
  IFS='|' read -r name command what every <<< "${t}"
  cat > "/etc/systemd/system/puffin-objectives-${name}.service" <<EOF
[Unit]
Description=puffin-bench ${what}
After=puffin-scheduler.service

[Service]
Type=oneshot
User=${PB_USER}
Environment=PB_DATA=${PB_DATA}
Environment=PATH=${NIX_BIN}:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
Environment=HOME=${PB_HOME}
ExecStart=/bin/bash ${TOOLS}/${command}
CPUAffinity=0
CPUSchedulingPolicy=idle
Nice=19
EOF
  cat > "/etc/systemd/system/puffin-objectives-${name}.timer" <<EOF
[Unit]
Description=puffin-bench ${what}, every ${every} minutes
PartOf=puffin-bench.target

[Timer]
OnCalendar=*:0/${every}

[Install]
WantedBy=puffin-bench.target
EOF
done
systemctl daemon-reload
systemctl enable puffin-bench.target "${SERVICES[@]/#/puffin-}" puffin-objectives-live.timer puffin-objectives-report.timer
# the timers replace the cron lines of these tools: both would run them twice
if crontab -u "${PB_USER}" -l 2> /dev/null | grep -qE '^[^#]*objectives_(live|report)\.sh'; then
  echo "WARNING: the crontab of ${PB_USER} still runs the objectives tools (crontab -u ${PB_USER} -e): remove those"
  echo "lines, the timers puffin-objectives-live and puffin-objectives-report run them now"
fi

Step "sudoers"
# the scheduler keeps users' sessions (user.slice), services and containers (system.slice) and virtual machines
# (machine.slice) off the CPUs of its steps while they run (samples/scheduler.sudoers)
for slice in user.slice system.slice machine.slice; do
  echo "${PB_USER} ALL=(root) NOPASSWD: /usr/bin/systemctl set-property --runtime ${slice} AllowedCPUs=*"
done > /etc/sudoers.d/puffin-bench
chmod 440 /etc/sudoers.d/puffin-bench
visudo -cf /etc/sudoers.d/puffin-bench
echo "WARNING: while steps run, every service and container of this machine (system.slice, machine.slice), also"
echo "those of other users, only gets the CPUs no step holds; remove their lines from /etc/sudoers.d/puffin-bench"
echo "if they must keep all CPUs"

Step "Check the login shell of the services"
if ! out="$( sudo -u "${PB_USER}" env -i HOME="${PB_HOME}" PATH="${NIX_BIN}:/usr/bin:/bin" bash -l -c 'echo login-shell-ok' < /dev/null 2>&1 )" ||
    [[ "${out}" != *login-shell-ok* ]]; then
  echo "ERROR: a login bash with HOME=${PB_HOME} does not run commands: ${out}"
  exit 1
fi
echo "OK: login bash runs commands"

Step "Check Nix store access for ${PB_USER}"
probe="$( mktemp )"
chmod 644 "${probe}"
if sudo -u "${PB_USER}" env PATH="${NIX_BIN}:${PATH}" nix-store --add "${probe}" > /dev/null; then
  echo "OK: ${PB_USER} can use the Nix store"
else
  echo "ERROR: ${PB_USER} cannot use the Nix store (nix-daemon running? group nix-users?)"
  rm -f "${probe}"
  exit 1
fi
rm -f "${probe}"

cat <<EOF

System setup done. Next, as ${PB_USER} (no sudo):
  PB_BIN=${PB_BIN} PB_DATA=${PB_DATA} bash ${SRC}/tlspuffin/scripts/test_machine/deploy.sh
then start the services:
  sudo systemctl start puffin-bench.target
EOF
