#!/usr/bin/env bash
set -euo pipefail
update="$1"
healthcheck="$2"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$work"/{bin,project/config}
printf 'test-value\n' > "$work/project/config/config.toml"
export PITROVE_DIR="$work/project"
export PITROVE_TEST_WORK="$work"
export PATH="$work/bin:$PATH"

cat > "$work/bin/git" <<'GIT'
#!/usr/bin/env bash
if [[ "$*" == 'branch --show-current' ]]; then
    case "$CASE" in
        detached) echo "" ;;
        custom) echo feature ;;
        stable-cron) echo main ;;
        *) echo develop ;;
    esac
elif [[ "$*" == 'pull --ff-only origin develop' ]]; then
    touch "$PITROVE_TEST_WORK/pull-attempted"
    [[ "$CASE" != pull-failure ]] || exit 1
    if [[ "$CASE" != cron-current ]]; then touch "$PITROVE_TEST_WORK/pulled"; fi
elif [[ "$*" == 'diff --quiet' || "$*" == 'diff --cached --quiet' ]]; then
    exit 0
elif [[ "$*" == 'rev-parse HEAD' ]]; then
    if [[ -e "$PITROVE_TEST_WORK/pulled" ]]; then echo next-revision; else echo prior-revision; fi
elif [[ "$*" == 'reset --keep prior-revision' ]]; then
    touch "$PITROVE_TEST_WORK/git-rolled-back"
else
    exit 2
fi
GIT
cat > "$work/bin/docker" <<'DOCKER'
#!/usr/bin/env bash
set -eu
printf '%s\n' "$*" >> "$PITROVE_TEST_WORK/docker"
case "$*" in
    'compose config --images pitrove') echo pitrove-unit ;;
    'inspect --format={{.Image}} piTrove') echo sha256:old ;;
    'inspect --format={{.Config.Image}} piTrove') echo pitrove-unit ;;
    *'range .Mounts'*) ;;
    'compose stop pitrove') ;;
    'image tag sha256:old pitrove:rollback'|'compose build pitrove') ;;
    'image inspect --format={{.Id}} pitrove-unit') echo sha256:new ;;
    'image tag sha256:old pitrove-unit') touch "$PITROVE_TEST_WORK/rolled-back" ;;
    'compose up -d --force-recreate pitrove')
        if [[ ! -f "$PITROVE_TEST_WORK/rolled-back" ]]; then
            [[ "$CASE" != start-failure ]] || exit 1
            printf 'attempted-update\n' > "$PITROVE_DIR/config/config.toml"
        fi ;;

    'inspect --format={{.Image}} {{if .State.Health}}{{.State.Health.Status}}{{else}}none{{end}} piTrove')
        if [[ "$CASE" == success ]]; then
            echo 'sha256:new healthy'
        else
            echo 'sha256:old healthy'
        fi ;;
    *) exit 2 ;;
esac
DOCKER
printf '#!/usr/bin/env bash\nexit 0\n' > "$work/bin/sleep"
printf '#!/usr/bin/env bash\nexit 1\n' > "$work/bin/systemctl"
chmod +x "$work"/bin/*
for scenario in success pull-failure start-failure stale-container; do
    export CASE="$scenario"
    : > "$work/docker"
    rm -f "$work/rolled-back" "$work/git-rolled-back" "$work/pulled" "$work/pull-attempted"
    printf 'test-value\n' > "$work/project/config/config.toml"
    if bash "$update" > "$work/update.log" 2>&1; then
        [[ "$scenario" == success ]]
        grep -qx 'Update healthy' "$work/update.log"
    else
        [[ "$scenario" != success ]]
        if [[ "$scenario" == pull-failure ]]; then
            [[ ! -s "$work/docker" ]]
        else
            grep -qx 'compose up -d --force-recreate pitrove' "$work/docker"
            grep -qx 'Previous image restored' "$work/update.log"
            [[ -f "$work/git-rolled-back" ]]
            grep -qx 'test-value' "$work/project/config/config.toml"
        fi
    fi
done
[[ "$(stat -c '%a' "$work/project/backups")" == 700 ]]

# Older frame configurations use an unquoted resolution value.
export CASE=cron-current
rm -f "$work/pulled" "$work/pull-attempted"
: > "$work/docker"
printf '[display]\nresolution = 1920,1080\n[updates]\nauto_update = false\n[updates]\nauto_update = "true" # scheduled\n' > "$work/project/config/config.toml"
bash "$update" --cron > "$work/update.log"
grep -qx 'piTrove is up to date' "$work/update.log"
[[ ! -s "$work/docker" && -f "$work/pull-attempted" ]]
rm -f "$work/pull-attempted"
for scenario in detached custom stable-cron; do
    export CASE="$scenario"
    args=()
    if [[ "$scenario" == stable-cron ]]; then args=(--cron); fi
    if bash "$update" "${args[@]}" > "$work/update.log" 2>&1; then exit 1; fi
    grep -q 'Cannot update from' "$work/update.log"
    [[ ! -e "$work/pull-attempted" && ! -s "$work/docker" ]]
done
export CASE=pull-failure
printf '[updates]\nauto_update = false\n' > "$work/project/config/config.toml"
bash "$update" --cron
[[ ! -s "$work/docker" ]]

export PITROVE_HEARTBEAT="$work/heartbeat"
up=$(awk '{print int($1)}' /proc/uptime)
printf '%s\n' "$up" > "$PITROVE_HEARTBEAT"
bash "$healthcheck" | grep -qx healthy
for value in '' 'invalid' "$(( up + 7200 ))" "$(( up - 7200 ))"; do
    printf '%s\n' "$value" > "$PITROVE_HEARTBEAT"
    if bash "$healthcheck" >/dev/null; then
        echo "invalid or stale heartbeat reported healthy" >&2
        exit 1
    fi
done
echo "update rollback, image identity, and heartbeat checks passed"
