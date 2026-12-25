#!/usr/bin/env bash

# Called by the VS Code task with the workspace path and selected ESP-IDF target.
set -euo pipefail

if (( $# != 2 )); then
    printf 'Usage: %s <workspace> <target>\n' "$0" >&2
    exit 1
fi

workspace=$1
target=$2
case "$target" in
    esp32|esp32s2|esp32s3) ;;
    *) printf 'Unsupported target: %s\n' "$target" >&2; exit 1 ;;
esac

cd -- "$workspace"
shopt -s nullglob
options=()
for file in sdkconfig.defaults sdkconfig.defaults_psram sdkconfig.defaults.*; do
    [[ -f "$file" ]] || continue
    case "$file" in
        # ESP-IDF loads target-specific companion files automatically.
        *.esp32s2|*.esp32s3) continue ;;
    esac
    options+=("$file")
done

if (( ${#options[@]} == 0 )); then
    printf 'No defaults files found in %s\n' "$workspace" >&2
    exit 1
fi

printf 'Select defaults files in order (including sdkconfig.defaults if needed):\n'
i=0
for file in "${options[@]}"; do
    i=$((i + 1))
    printf '  %d) %s\n' "$i" "$file"
done

while true; do
    printf 'Enter numbers separated by spaces (or q to cancel): '
    if ! read -r -a choices; then
        printf '\nSelection cancelled.\n' >&2
        exit 1
    fi
    if [[ ${#choices[@]} -eq 1 && ${choices[0]} == q ]]; then
        printf 'Selection cancelled.\n'
        exit 0
    fi
    if [[ ${#choices[@]} -eq 0 ]]; then
        printf 'Select at least one number.\n' >&2
        continue
    fi

    # Keep the chosen order: later defaults override earlier files.
    defaults=()
    declare -A selected=()
    valid=1
    for choice in "${choices[@]}"; do
        if [[ ! $choice =~ ^[1-9][0-9]{0,2}$ ]] || (( choice > ${#options[@]} )); then
            printf 'Invalid selection: %s\n' "$choice" >&2
            valid=0
            break
        fi
        if [[ -v selected[$choice] ]]; then
            printf 'Duplicate selection: %s\n' "$choice" >&2
            valid=0
            break
        fi
        selected[$choice]=1
        defaults+=("${options[choice - 1]}")
    done
    unset selected
    if [[ $valid == 1 ]]; then
        break
    fi
done

# CMake expects a single semicolon-separated list; set-target recreates sdkconfig.
defaults_arg=$(IFS=';'; printf '%s' "${defaults[*]}")
printf 'Applying %s for %s.\n' "$defaults_arg" "$target"
exec docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$workspace:$workspace" -w "$workspace" espressif/idf:v5.5.5 \
    idf.py -D "SDKCONFIG_DEFAULTS=$defaults_arg" set-target "$target"
