# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 BaoMaoCat
"""Run from android-app on Windows with WSL. Only write disposable fixtures under app/build."""
import hashlib
import shlex
import subprocess
import tempfile
import textwrap
from pathlib import Path

Path("app/build").mkdir(exist_ok=True)
kt = Path("app/src/main/java/com/isolview/manager/NodeOverride.kt").read_text(encoding="utf8")
merge = textwrap.dedent(kt.split('internal val merge = """')[1].split('"""')[0]).strip().replace("§","$")
script = kt.rsplit('val script = """',1)[1].split('"""')[0].replace("${'$'}","$").replace("${quote(merge)}",shlex.quote(merge))

# Render the same shell script with an isolated storage root.
with tempfile.TemporaryDirectory(dir="app/build") as d:
    base=Path(d).resolve().relative_to(Path.cwd())
    table=base/'source'
    data=b"#ISOL_ENTRIES v3\nM 1 2 dev 0 0 0 0 4096\nE /etc d 16877 0 0 2 10\n"
    table.write_bytes(data)
    root=base.as_posix()+'/profiles'
    script=script.replace("${quote(recipe.source)}",table.as_posix()).replace("/data/isolation",base.as_posix()).replace("$root",root).replace("$dir",root+'/test')
    row=b"E /etc/test f 33188 0 0 1 42 0 0 0 1 0 1 0 1 0 1 0 2047 0 0 0\n"
    def run(before,ok=True):
        cmd=script.replace("$sourceHash",hashlib.sha256(before).hexdigest())
        runner=base/'run.sh'
        runner.write_bytes(cmd.encode())
        p=subprocess.run(["wsl","-d","Ubuntu-22.04","-u","root","--exec","bash",runner.as_posix()],input=b"\n"+row,capture_output=True)
        assert (p.returncode==0)==ok,(p.stdout,p.stderr)
        if ok:
            dst=Path(p.stdout.decode().strip())
            assert dst.read_bytes()==before+row and table.read_bytes()==before
            return dst
    out=run(data)
    out.write_bytes(b"broken")
    assert run(data)==out
    out.unlink()
    assert run(data)==out
    newer=data+b"E /etc/b f 33188 1 2 1 12\n"
    table.write_bytes(newer)
    run(data,False)
    assert run(newer)!=out
    table.write_bytes(data+row)
    run(data+row,False)
    print("copy creation, repair, missing copy, changed source, concurrent change, conflict and source preservation passed")
