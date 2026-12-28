# perf flame graph analysis service install bundle

Deploys the perf flame graph analysis web page (perfAnalyzer/web) on an Ubuntu VM: upload perf data packages captured on the boards,
and flame graphs, hotspot reports and bottleneck reports are generated automatically. The bundle contains all the tools needed to run it:

| Content | Install location | Description |
| --- | --- | --- |
| perfAnalyzer project | `/opt/perf-web/perfAnalyzer` | perf_analyzer (built during installation), script/gen_flame.sh, perf_bottleneck.sh |
| Web service | source in `/opt/perf-web/perfAnalyzer/web`, web pages in `/var/www/html/perf` | lighttpd + C++ CGI web pages, background worker |
| FlameGraph | `/opt/perf-web/FlameGraph` | flamegraph.pl |
| perf | `/usr/local/bin/perf` → `/opt/perf-web/perf` | installed only when the system has no working perf; only the libraries the system lacks are added |
| Cross toolchain | `/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot` | same path as on the development machine; gen_flame.sh uses its strip to check the version of the program on the board, it can also be used for cross-compiling |
| Symbol tables | not in the bundle; uploaded in the web page after deployment, stored in `/var/lib/perf-web/symfs` | symbol table package built by G4 (`*.syms.tar.gz`), used by the flame graphs to resolve user-space function names |

`MANIFEST.txt` in the bundle records the versions of perf and the toolchain.

## Requirements

- Ubuntu 22.04 or later, x86_64
- A normal user that can sudo (the background worker runs as this user)
- Port 80 free (lighttpd)
- About 2 GB of disk (the toolchain is about 800 MB)
- Access to the apt package sources; when offline use `--no-apt` and install lighttpd, g++, make, python3, perl, file beforehand

## Installation

```sh
sha256sum -c perf-web-bundle-*.tar.gz.sha256     # optional: verify
tar -xzf perf-web-bundle-*.tar.gz
cd perf-web-bundle-*
sudo ./setup.sh
```

Then open `http://<VM IP>/perf/` and first upload the symbol table package built by G4 under "Symbol Table" on the left of the web page (see "Usage" below).
Running `setup.sh` again updates the installation: the programs are replaced, while uploaded symbol tables, existing jobs and the configuration in `/etc/perf-web/perf-web.conf` are kept; the toolchain is skipped when its directory already exists (`--force-toolchain` overwrites it).
The web service source installed by older bundles in `/opt/perf-web/perf_web` is deleted after the update (it is now in `/opt/perf-web/perfAnalyzer/web`).

| Option | Description |
| --- | --- |
| `--no-apt` | do not call apt (offline environment), only report missing packages |
| `--user NAME` | run the worker as NAME (default: the user running sudo) |
| `--force-toolchain` | overwrite the toolchain directory even if it exists |
| `uninstall` | uninstall the web service and `/opt/perf-web`, keep job data and toolchain (`uninstall.sh` can also be used, see below) |
| `purge` | same as above, and delete the job data `/var/lib/perf-web` |

## Uninstall

The bundle includes an uninstall script `uninstall.sh`; run it in the extracted bundle directory (if the bundle was deleted after installation, take `uninstall.sh` from any version of the bundle):

```sh
cd perf-web-bundle-*
sudo ./uninstall.sh              # uninstall, keep job data and cross toolchain
sudo ./uninstall.sh --purge      # also delete job data and uploaded symbol tables (/var/lib/perf-web)
sudo ./uninstall.sh --all        # also delete job data and the cross toolchain
```

Before running it lists what will be deleted and kept and asks for confirmation (`-y` skips it). Deleted: web pages `/var/www/html/perf`, lighttpd configuration
`20-perf-web.conf`, the worker service, `/usr/local/lib/perf-web`, `/etc/perf-web`, `/opt/perf-web`, and
`/usr/local/bin/perf` when it points to `/opt/perf-web`. Packages installed with apt (lighttpd, g++, etc.) are not removed, and lighttpd's mod_cgi stays enabled.

## Usage

1. Capture on the board: PerfMonitor results (`/data/perfwork/PerfMonitor/*.tar.gz`) or the package made by `perf_capture.sh -z`
2. Under "Symbol Table" on the left of the web page, upload the symbol table package `G4_Builder/symbols/<rootfs>.syms.tar.gz` from the same build as the board firmware
   (a few MB; upload it again after a firmware update; rootfs_partition_unstripped directories are no longer accepted). Without it the flame graphs show only kernel function names
3. Upload the .tar.gz in the web page, wait in the job list until processing is done, then view the flame graphs, hotspot report and bottleneck report

A "Version mismatch" warning in the job details means the program on the board and the symbol tables are not from the same build, so function names may be wrong.

## Troubleshooting

| Symptom | Action |
| --- | --- |
| Web page does not open | `systemctl status lighttpd`; when other machines cannot reach it, check the firewall: `sudo ufw allow 80/tcp` |
| Job stays "Queued" | `systemctl status perf-web-worker.path`, `journalctl -u perf-web-worker.service` |
| perf not found / perf does not run | `sudo apt-get install linux-tools-generic linux-tools-$(uname -r)`, then run `setup.sh` again |
| Function names not resolved | make sure the symbol table package was uploaded in the web page and matches the firmware; check the job's gen_flame.log |

More information in `/opt/perf-web/perfAnalyzer/README.md` and `/opt/perf-web/perfAnalyzer/web/README.md`.

## Building the bundle (on the development machine)

```sh
cd perfAnalyzer/package
./build_package.sh                                   # default: programs + perf + ARM toolchain
./build_package.sh -t none                           # without toolchain (about 20 MB)
```

Output is `perfAnalyzer/dist/perf-web-bundle-<date>.tar.gz`.
