#!/bin/bash
COUNT=1000
SUCCESS=0
START=$(date +%s%N)

for i in $(seq 1 $COUNT); do
    response=$(echo "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n" | nc -q1 localhost 8080 2>/dev/null)
    if [ $? -eq 0 ]; then
        SUCCESS=$((SUCCESS + 1))
    fi
done

END=$(date +%s%N)
ELAPSED=$(( (END - START) / 1000000 ))
echo "Completed $SUCCESS/$COUNT requests in ${ELAPSED}ms"
echo "Requests/sec: $(( SUCCESS * 1000 / ELAPSED ))"
