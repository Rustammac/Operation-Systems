#!/bin/sh
set -u


DATA_DIR="/app/data"


LOCK_FILE="$DATA_DIR/.lock"


CONTAINER_ID=$(cat /proc/sys/kernel/random/uuid)


sequence=1


mkdir -p "$DATA_DIR"


exec 9>"$LOCK_FILE"

while :
do
    flock -x 9

    number=1

    while :
    do
        filename=$(printf '%03d' "$number")
        filepath="$DATA_DIR/$filename"

        if [ ! -e "$filepath" ]; then
            : > "$filepath"
            break
        fi

        number=$((number + 1))
    done

    flock -u 9

    printf 'Container ID: %s\nSequence: %s\n' \
        "$CONTAINER_ID" "$sequence" > "$filepath"

    sleep 1

    rm -f "$filepath"

    sequence=$((sequence + 1))

    sleep 1
done