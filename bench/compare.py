#!/usr/bin/env python3
"""Interleave the immutable baseline ELF, fixed proxy, and NGINX in one runtime container."""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]


def compare(args, extra):
    if not re.fullmatch(r'[a-z0-9][a-z0-9_.-]*',args.label):raise ValueError('invalid output label')
    output=ROOT/'bench/results'/args.label
    if output.exists():raise FileExistsError(output)
    before=subprocess.check_output(['docker','image','inspect',args.before_image,'--format','{{.Id}}'],text=True).strip()
    after=subprocess.check_output(['docker','image','inspect',args.after_image,'--format','{{.Id}}'],text=True).strip()
    with tempfile.TemporaryDirectory(prefix='tcp-lb-baseline-') as directory:
        binary=Path(directory)/'proxy'
        container=subprocess.check_output(['docker','create','--entrypoint','/bin/true',before],text=True).strip()
        try:
            subprocess.run(['docker','cp',container+':/usr/local/bin/proxy',str(binary)],check=True)
        finally:
            subprocess.run(['docker','rm',container],check=True,stdout=subprocess.DEVNULL)
        binary.chmod(0o555)
        command=['bash',str(ROOT/'bench/run.sh'),args.label,after,'--targets','before','after','nginx',
                 '--baseline-binary','/baseline/proxy',*extra]
        result=subprocess.run(command,cwd=ROOT,env={**os.environ,'BENCH_BASELINE_BINARY':str(binary)})
        manifest={'baseline_image':before,'fixed_image':after,'baseline_sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),
                  'command':['bash','bench/run.sh',*command[2:]],'run_exit_code':result.returncode,
                  'runtime':'Both proxy ELFs use the same fixed-image libraries; baseline binary bind is read-only.'}
        if result.returncode==0 and output.is_dir():(output/'images.json').write_text(json.dumps(manifest,indent=2)+'\n')
        result.check_returncode()


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--before-image',default='tcp-lb-bench:before')
    p.add_argument('--after-image',default='tcp-lb-bench:after')
    p.add_argument('--label',default='comparison')
    args,extra=p.parse_known_args()
    compare(args,extra)
