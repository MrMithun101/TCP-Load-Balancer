#!/usr/bin/env python3
"""Upload a release and deploy backends first, then the proxy using AWS SSM."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time


def aws(*args):
    result = subprocess.run(["aws", *args, "--output", "json"], check=True, capture_output=True, text=True)
    return json.loads(result.stdout) if result.stdout.strip() else {}


def deploy(args):
    digest = hashlib.sha256(args.release.read_bytes()).hexdigest()
    key = f"releases/{digest}.tgz"
    subprocess.run(["aws", "s3", "cp", str(args.release), f"s3://{args.bucket}/{key}"], check=True)

    def install(instances):
        result = aws("ssm", "send-command", "--instance-ids", *instances,
                     "--document-name", args.document, "--document-version", "$LATEST",
                     "--parameters", json.dumps({"ReleaseKey": [key], "Sha256": [digest]}),
                     "--cloud-watch-output-config", json.dumps({"CloudWatchOutputEnabled": True, "CloudWatchLogGroupName": args.log_group}),
                     "--comment", f"TCP LB release {digest}")
        command = result["Command"]["CommandId"]
        pending = set(instances)
        deadline = time.monotonic() + 1300
        while pending and time.monotonic() < deadline:
            for instance in list(pending):
                try:
                    status = aws("ssm", "get-command-invocation", "--command-id", command, "--instance-id", instance)
                except subprocess.CalledProcessError as error:
                    if "InvocationDoesNotExist" in error.stderr:
                        continue  # Run Command is eventually consistent.
                    raise
                if status["Status"] == "Success":
                    print(f"Deployed {digest} to {instance}", flush=True)
                    pending.remove(instance)
                elif status["Status"] not in ("Pending", "InProgress", "Delayed"):
                    raise RuntimeError(f"{instance}: {status['Status']}\n{status.get('StandardErrorContent', '')}\n{status.get('StandardOutputContent', '')}")
            if pending:
                time.sleep(5)
        if pending:
            raise TimeoutError(f"Deployment timed out: {sorted(pending)}; SSM command {command}")

    install(args.backends.split(","))
    install([args.proxy])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release", type=Path, required=True)
    parser.add_argument("--bucket", required=True)
    parser.add_argument("--document", required=True)
    parser.add_argument("--proxy", required=True)
    parser.add_argument("--backends", required=True, help="Comma-separated EC2 instance IDs")
    parser.add_argument("--log-group", required=True)
    deploy(parser.parse_args())
