# Recipes assume the flake dev shell (direnv via .envrc, or `nix develop`).

host := env("BMP_HOST", "bmcam.local")
port := env("BMP_PORT", "/dev/ttyACM0")

default:
    @just --list

# build firmware; variant: ncm | heapdebug | usbtrace (separate build dir each)
build variant="":
    #!/usr/bin/env bash
    set -euo pipefail
    case "{{variant}}" in
        "") exec idf.py build ;;
        ncm) dir=build-ncm ;;
        heapdebug) dir=build-heapdbg ;;
        usbtrace) dir=build-trace ;;
        *) echo "unknown variant {{variant}}" >&2; exit 1 ;;
    esac
    exec idf.py -B "$dir" -DSDKCONFIG="$dir/sdkconfig" \
        -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.{{variant}}" build

# flash over the CH343 UART and open the monitor
flash: build
    idf.py -p {{port}} flash monitor

monitor:
    idf.py -p {{port}} monitor

# OTA over WiFi; variant as for build
ota variant="": (build variant) bmtool
    #!/usr/bin/env bash
    set -euo pipefail
    case "{{variant}}" in
        "") dir=build ;; ncm) dir=build-ncm ;; heapdebug) dir=build-heapdbg ;; usbtrace) dir=build-trace ;;
    esac
    exec build/bmtool ota -host {{host}} "$dir/bm-proxy.bin"

bmtool:
    @mkdir -p build
    go build -o build/bmtool ./tools/bmtool

# fake camera on the USB NIC (needs root for :80/:443)
mockcam: bmtool
    sudo build/bmtool mockcam -addr 192.168.7.2

check: bmtool
    build/bmtool check -host {{host}}

stress soak="120s": bmtool
    build/bmtool stress -host {{host}} -soak {{soak}}

# format, tidy, analyzer, go; e.g. `just lint tidy`
lint *checks:
    go run ./tools/lint {{checks}}

fmt:
    go run ./tools/lint -fix format go

status:
    curl -s {{host}}:8080/status

log:
    curl -s {{host}}:8080/log

coredump:
    curl -sfo build/core.elf {{host}}:8080/coredump
    esp-coredump info_corefile -c build/core.elf build/bm-proxy.elf

# regenerate sdkconfig from defaults (+ sdkconfig.local) after editing them
reconfig:
    rm -f sdkconfig
    idf.py reconfigure

clean:
    rm -rf build build-ncm build-heapdbg build-trace build-ncm-dbg sdkconfig sdkconfig.old
