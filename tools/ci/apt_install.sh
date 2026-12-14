#!/usr/bin/env bash
# Install packages on a disposable Ubuntu runner. Never rewrite Ubuntu's sources.
set -euo pipefail

# Buffer deb822 URIs until the end of the stanza since Enabled can follow URIs.
source_uris() {
    awk '
        function end_stanza() {
            if (!disabled) printf "%s", urls
            urls = ""
            uris = disabled = 0
        }
        /^[[:space:]]*$/ { end_stanza(); next }
        { sub(/#.*/, "") }
        $1 == "deb" || $1 == "deb-src" {
            sub(/^[[:space:]]*deb(-src)?[[:space:]]+(\[[^]]*\][[:space:]]+)?/, "")
            print $1
            next
        }
        /^[^[:space:]]/ {
            uris = tolower($0) ~ /^uris:/
            if (tolower($0) ~ /^enabled:[[:space:]]*(no|false|off|0)[[:space:]]*$/) disabled = 1
            sub(/^[^:]+:/, "")
        }
        uris { for (i = 1; i <= NF; ++i) urls = urls $i "\n" }
        END { end_stanza() }
    ' "$1"
}

is_ubuntu_uri() {
    local uri=$1 path urls url
    local ubuntu='^https?://([a-z0-9-]+\.)*ubuntu\.com(:[0-9]+)?(/|$)'
    case ${uri,,} in
        mirror+file:*)
            path=${uri#*:}
            [[ -f $path && -r $path ]] || return 1
            # A mirror URL can be followed by priority and other metadata.
            urls=$(awk '{ sub(/#.*/, "") } NF { print $1 }' < "$path") || return 1
            [[ -n $urls ]] || return 1
            ;;
        mirror:*|mirror+http:*|mirror+https:*) return 1 ;;
        *) urls=$uri ;;
    esac
    while IFS= read -r url; do
        [[ ${url,,} =~ $ubuntu ]] || return 1
    done <<< "$urls"
}

disable_third_party_sources() {
    local apt_dir=$1 file uris uri has_ubuntu=false
    local -a disabled=()
    for file in "$apt_dir/sources.list" "$apt_dir/sources.list.d/"*.{list,sources}; do
        [[ -f $file ]] || continue
        uris=$(source_uris "$file") || return 1
        [[ -n $uris ]] || continue
        while IFS= read -r uri; do
            is_ubuntu_uri "$uri" && continue
            sudo mv -- "$file" "$file.disabled" || return 1
            disabled+=("$file")
            printf 'Disabled non-Ubuntu apt source %s\n' "$file"
            continue 2
        done <<< "$uris"
        # A later non-Ubuntu URI would have disabled the entire file.
        has_ubuntu=true
    done
    if [[ $has_ubuntu == false ]]; then
        printf 'No enabled Ubuntu apt source remains. Disabled %s.\n' "${disabled[*]:-no files}" >&2
        return 1
    fi
}

apt_install() {
    local apt_dir=$1
    shift
    if (( $# == 0 )); then
        echo 'Usage: tools/ci/apt_install.sh <packages...>' >&2
        return 2
    fi

    local stamp="$RUNNER_TEMP/luminumbra-apt-updated"
    local -a apt=(sudo timeout --kill-after=30s 5m apt-get
        -o Acquire::Retries=3 -o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30)

    disable_third_party_sources "$apt_dir" || return 1
    # The shader compiler and optional native dependencies share one job.
    if [[ ! -f $stamp ]]; then
        "${apt[@]}" update
        touch "$stamp"
    fi
    "${apt[@]}" install -y --no-install-recommends "$@"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    if [[ ${RUNNER_ENVIRONMENT:-} != github-hosted ]]; then
        echo 'Only use apt_install.sh on disposable GitHub-hosted runners.' >&2
        exit 1
    fi
    apt_install /etc/apt "$@"
fi
