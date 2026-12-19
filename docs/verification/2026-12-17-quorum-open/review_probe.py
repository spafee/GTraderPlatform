"""Run the delayed-review case in a disposable local etcd cluster."""
import argparse
import base64
import json
from pathlib import Path
import resource
import subprocess
import sys

def probe(lab, binary, output, etcd_dir, repeats, old):
    cluster=lab.Cluster(etcd_dir,output)
    try:
        cluster.start()
        port=cluster.clients[0].rsplit(":",1)[1]
        for i in range(repeats):
            result=subprocess.run([str(binary.resolve(strict=True)), "--review-loopback",
                                   port,str(cluster.cluster)],cwd=cluster.root,env=cluster.env,
                                  capture_output=True,text=True,timeout=30)
            if old:
                assert result.returncode==-6 and "!candidate.open" in result.stderr, result
            else:
                assert result.returncode==0, result
            cluster.health(retry=False)
            snapshot=cluster.ctl(cluster.clients[:1],"get","/gtrader/offline/gro2/v1/","--prefix")
            assert snapshot.returncode==0
            response=json.loads(snapshot.stdout)
            assert int(response["header"]["cluster_id"])==cluster.cluster
            entries={base64.b64decode(k["key"]):k for k in response["kvs"]}
            assert len(entries)==2*(i+1)
            for key, row in entries.items():
                if key.endswith(b"/review"): continue
                notice=entries[key+b"/review"]
                assert int(row["version"])==(3 if old else 2)
                assert int(notice["version"])==1
                assert base64.b64decode(notice["value"]).startswith(b"G2A1")
                assert (int(row["mod_revision"])>int(notice["mod_revision"]))==old
            print(json.dumps(dict(case="delayed_review",attempt=i+1,
                                  head_version=3 if old else 2,post_notice_token_change=old)))
    finally:
        cluster.close()

if __name__=="__main__":
    if not __debug__:raise RuntimeError("Enable assertions")
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    parser.add_argument("--etcd-dir",type=Path,required=True)
    parser.add_argument("--repeats",type=int,default=3)
    parser.add_argument("--expect-old-failure",action="store_true")
    args=parser.parse_args()
    assert 1<=args.repeats<=100
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    sys.path.insert(0,str(Path.cwd()/"tools"))
    import gro2_quorum_lab
    probe(gro2_quorum_lab,args.binary,args.output,args.etcd_dir,args.repeats,args.expect_old_failure)
