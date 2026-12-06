#!/usr/bin/env python3
"""Build the same benchmark harness around a recorded Git revision or the current working tree."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]


def build(args):
    with tempfile.TemporaryDirectory(prefix='tcp-lb-bench-') as directory:
        context=Path(directory)
        if args.ref:
            names=subprocess.check_output(['git','ls-tree','--name-only',args.ref],cwd=ROOT,text=True).splitlines()
            names=[name for name in names if name=='CMakeLists.txt' or name.endswith(('.cpp','.h'))]
            for name in names:
                (context/name).write_bytes(subprocess.check_output(['git','show',f'{args.ref}:{name}'],cwd=ROOT))
        else:
            for path in [ROOT/'CMakeLists.txt',*ROOT.glob('*.cpp'),*ROOT.glob('*.h')]:shutil.copy2(path,context/path.name)
        shutil.copytree(ROOT/'bench',context/'bench',ignore=shutil.ignore_patterns('results','__pycache__'))
        subprocess.run(['docker','build','-f',str(context/'bench/Dockerfile'),'-t',args.tag,str(context)],check=True,
                       env={**__import__('os').environ,'BUILDX_GIT_INFO':'false'})


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ref',help='Recorded baseline commit; omitted means current source')
    parser.add_argument('--tag',required=True)
    build(parser.parse_args())
