"""Module readiness/input tests; fake sources do not certify device permissions."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ANDROID = Path(os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME") or
               Path.home() / "AppData/Local/Android/Sdk") / "platforms/android-35/android.jar"


class ModuleGateTests(unittest.TestCase):
    def test_java_gate_against_profile_receipts(self):
        with tempfile.TemporaryDirectory(prefix="module-gate-", dir=ROOT / "_tmp") as folder:
            folder = Path(folder)
            source = folder / "ModuleGateTest.java"
            source.write_text(HARNESS, encoding="utf-8")
            classes = folder / "classes"
            classes.mkdir()
            subprocess.run([shutil.which("javac"), "-encoding", "UTF-8", "-source", "8", "-target", "8",
                            "-bootclasspath", str(ANDROID), "-cp", str(ANDROID), "-d", str(classes),
                            str(ROOT / "hook/CameraProfile.java"), str(ROOT / "hook/ModuleGate.java"), str(source)],
                           check=True, cwd=ROOT)
            # 2.4: C17 receipts carry only the "7.x" generation label; the gate itself sees a
            # real camera versionName from PackageManager.
            for generation, device_version in (("c16", "6.020.876"), ("c17", "7.012.379")):
                receipt = json.loads((ROOT / "_tmp/profile-build/profiles" / generation / "receipt.json").read_text(encoding="utf-8"))
                args = [generation, device_version, receipt["build_fingerprint"]]
                result = subprocess.run([shutil.which("java"), "-cp", os.pathsep.join((str(classes), str(ANDROID))),
                                         "com.xpanport.hook.ModuleGateTest", *args], cwd=ROOT, check=False,
                                        capture_output=True, text=True, encoding="utf-8", errors="replace")
                if result.returncode:
                    raise AssertionError(f"ModuleGateTest failed for {generation}:\n{result.stdout}{result.stderr}")


HARNESS = r'''package com.xpanport.hook;
public final class ModuleGateTest {
  static int checks;
  static void check(boolean ok, String why) { checks++; if (!ok) throw new AssertionError(why); }
  static class Source implements ModuleGate.Source {
    java.util.Map<String,String> props = new java.util.HashMap<String,String>();
    String model = "PJX110", fingerprint, version;
    long now; int reads, tearAt; boolean hostileFailure;
    Source(String[] a) {
      version=a[1]; fingerprint=a[2];
      props.put("debug.xpan.active","1"); props.put("debug.xpan.profile",a[0]);
      props.put("debug.xpan.token","01234567-0123-0123-0123-0123456789ab");
    }
    public String property(String n) { reads++; if(reads==tearAt) return "torn"; return props.get(n); }
    public String model(){return model;} public String fingerprint(){return fingerprint;}
    public String cameraVersion(){return version;} public String[] libraries(){return new String[0];}
    public String hash(String path){
      if(hostileFailure) throw new IllegalStateException("hostile");
      throw new AssertionError("hash must not be called in 2.3 gate");
    }
    public long elapsed(){return now;}
    ModuleGate gate(){return new ModuleGate(this,CameraProfile.select("PJX110",version,fingerprint));}
  }
  public static void main(String[] a){
    Source s=new Source(a); ModuleGate g=s.gate();
    check(g.verified(),"qualified model/generation refused");
    check(g.enabled(),"hot cache not used");
    check(s.reads>0,"state not read");
    s.now=3000;check(g.enabled(),"expired cache not rechecked");
    s.props.put("debug.xpan.active","0");check(!g.enabled(),"inactive cache accepted");
    s.props.put("debug.xpan.active","1");check(!g.verified(),"revoked process revived");
    s=new Source(a);g=s.gate();check(g.enabled(),"initial token refused");
    check(g.detail().contains("qualified"),"qualified detail absent");
    s.now=-1;check(g.enabled(),"clock rollback broke gate");
    s.props.put("debug.xpan.token","11234567-0123-0123-0123-0123456789ab");check(!g.enabled(),"reinstall adopted new token");
    for(String key:new String[]{"debug.xpan.active","debug.xpan.profile","debug.xpan.token"}){
      s=new Source(a);s.props.remove(key);check(!s.gate().enabled(),"missing state accepted: "+key);
    }
    for(int i=1;i<=12;i++){s=new Source(a);s.tearAt=i;check(!s.gate().verified(),"torn state accepted "+i);}
    s=new Source(a);s.model="PLK110";check(!s.gate().enabled(),"wrong model accepted");
    // ROM 指纹不再参与门禁。
    s=new Source(a);s.fingerprint=a[2]+"-ota";check(s.gate().enabled(),"ROM fingerprint drift wrongly blocked");
    // 同代际小版本放行，跨代际拒绝。
    s=new Source(a);g=s.gate();s.version=a[1].substring(0,1)+".999.1";check(g.enabled(),"same-generation camera update rejected");
    s=new Source(a);g=s.gate();s.version="8.013.51";check(!g.enabled(),"camera generation change accepted");
    s=new Source(a);s.hostileFailure=true;g=s.gate();check(g.enabled(),"hostile hash path touched");
    System.out.println("PASS "+a[0]+" ModuleGate "+checks+" checks; offline model/generation state tests only");
  }
}'''

if __name__ == "__main__":
    unittest.main(verbosity=2)
