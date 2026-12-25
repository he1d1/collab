"""Build a relocatable macOS app in local DerivedData, with nested signatures."""
import os
from pathlib import Path
import plistlib
import shutil
import subprocess as sp
import tempfile

root = Path(__file__).resolve().parents[1]
os.chdir(root)
base = Path.home()/"Library/Developer/Xcode/DerivedData/CollabMenu-local"
base.mkdir(parents=True, exist_ok=True)
app = Path(tempfile.mkdtemp(dir=base))/"Collab Menu.app"
mac = app/"Contents/MacOS"
lib = app/"Contents/Frameworks"
licenses = app/"Contents/Resources/Licenses"
for d in (mac,lib,licenses):
    d.mkdir(parents=True)
identity = os.environ.get("COLLAB_SIGN_IDENTITY","Apple Development:")
release = identity.startswith("Developer ID Application:")
def run(*cmd):
    sp.run(cmd,check=True)

info = dict(CFBundleName="Collab Menu", CFBundleDisplayName="Collab for Git",
            CFBundleExecutable="CollabMenu", CFBundlePackageType="APPL",
            CFBundleIdentifier="org.collabforgit.menu", CFBundleVersion="19",
            CFBundleShortVersionString="0.19.0", LSUIElement=True,
            LSMinimumSystemVersion=os.environ.get("MACOSX_DEPLOYMENT_TARGET","14.0"),
            CFBundleURLTypes=[dict(CFBundleURLName="Collab invitation",CFBundleURLSchemes=["collab"])])
(app/"Contents/Info.plist").write_bytes(plistlib.dumps(info))
run("make","-s","-j4","MACFUSE=0","rtc")
target = os.getenv("MACOSX_DEPLOYMENT_TARGET")
flags = ["-target", f"{os.uname().machine}-apple-macosx{target}"] if target else []
run("swiftc",*flags,"-O","-swift-version","5","-module-cache-path",base/"swift-cache",
    "macos/Menu.swift","-o",mac/"CollabMenu")

def sign(path):
    run("codesign","--force","--options","runtime","--timestamp" if release else "--timestamp=none",
        "--sign",identity,path)

brew = Path(sp.check_output(["brew","--prefix"],text=True).strip())
rtc = root/".rtc/dist/lib"
def bundle(source, dest):
    if dest.exists():
        return
    shutil.copyfile(source,dest)
    dest.chmod(0o755)
    deps = sp.check_output(["otool","-L",source],text=True).splitlines()[1:]
    edits = []
    if dest.parent == lib:
        edits += ["-id","@rpath/"+dest.name]
        deps = deps[1:]
    if dest.name == "git-collab-rtc":
        edits += ["-delete_rpath",rtc]
    for line in deps:
        path = line.strip().split(" (compatibility")[0]
        if path.startswith(("/System/","/usr/lib/")):
            continue
        name = Path(path).name
        if path.startswith("@rpath/"):
            dep = rtc/name
        elif path.startswith(str(brew)+"/"):
            dep = Path(path)
        else:
            raise RuntimeError(f"unexpected dependency {path}")
        bundle(dep,lib/name)
        edits += ["-change",path,"@loader_path/../Frameworks/"+name]
    if edits:
        run("install_name_tool",*edits,dest)
    sign(dest)

for exe in ["git-collab","git-collab-rtc"]:
    bundle(root/exe,mac/exe)
for component in [brew/"opt"/x for x in ("libgit2","openssl@3","libssh2","llhttp")] + [
        root/".rtc/source", *list((root/".rtc/source/deps").iterdir())]:
    for pattern in ["COPYING*", "LICENSE*", "License*"]:
        for f in component.glob(pattern):
            if f.is_file():
                name = "libdatachannel" if component.name == "source" else component.name
                shutil.copyfile(f, licenses/(name+"-"+f.name))
sign(app)
run("codesign","--verify","--deep","--strict",app)
print(app)
