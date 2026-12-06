-- wrk reports microseconds. Keep socket/status errors separate; they are not disjoint attempts.
function done(summary, latency, requests)
    local p50, p99 = 'null', 'null'
    if latency.max > 0 then
        p50 = string.format('%.6f', latency:percentile(50) / 1000)
        p99 = string.format('%.6f', latency:percentile(99) / 1000)
    end
    io.write(string.format('BENCH_JSON {"duration_seconds":%.6f,"responses":%d,"rps":%.6f,"p50_ms":%s,"p99_ms":%s,"bytes":%d,"errors":{"connect":%d,"read":%d,"write":%d,"status":%d,"timeout":%d}}\n',
        summary.duration / 1000000, summary.requests, summary.requests / (summary.duration / 1000000),
        p50, p99, summary.bytes, summary.errors.connect, summary.errors.read, summary.errors.write, summary.errors.status, summary.errors.timeout))
end
