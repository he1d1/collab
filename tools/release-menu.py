"""Build and notarize a Mac release, then generate a local Homebrew cask.

No publishing. Set COLLAB_SIGN_IDENTITY and NOTARY_PROFILE before running.
"""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import plistlib
import re
import subprocess as sp
import sys
import tempfile


def cask(url, version, archive):
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    return f'''cask "collab-for-git" do
  version "{version}"
  sha256 "{digest}"

  url "{url}/{archive.name}"
  name "Collab for Git"
  desc "Collaborate on Git checkouts over WebRTC"
  homepage "https://collab.heidi.codes/"

  depends_on arch: :arm64
  app "Collab Menu.app"
  binary "#{{appdir}}/Collab Menu.app/Contents/MacOS/git-collab"
end
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("url", help="HTTPS directory for the final zip")
    parser.add_argument("output", type=Path, help="new local output directory")
    args = parser.parse_args()
    url = args.url.rstrip("/")
    if not re.fullmatch(r"https://[a-zA-Z0-9.-]+(?:/[a-zA-Z0-9._~-]+)*", url):
        parser.error("provide an HTTPS directory URL without credentials or query parameters")
    if platform.machine() != "arm64":
        parser.error("this cask targets Apple Silicon")
    if not os.getenv("COLLAB_SIGN_IDENTITY", "").startswith("Developer ID Application:"):
        parser.error("set COLLAB_SIGN_IDENTITY to a Developer ID Application identity")
    profile = os.getenv("NOTARY_PROFILE")
    if not profile:
        parser.error("set NOTARY_PROFILE to your notarytool keychain profile name")
    args.output.mkdir()
    build = Path(__file__).with_name("build-menu.py")
    app = Path(sp.check_output([sys.executable, build], text=True).splitlines()[-1])
    info = plistlib.loads((app/"Contents/Info.plist").read_bytes())
    version = info["CFBundleShortVersionString"]

    def run(*cmd):
        sp.run(cmd, check=True)

    with tempfile.TemporaryDirectory() as tmp:
        upload = Path(tmp)/"submit.zip"
        run("ditto", "-c", "-k", "--keepParent", app, upload)
        run("xcrun", "notarytool", "submit", upload, "--keychain-profile", profile, "--wait")
    run("xcrun", "stapler", "staple", app)
    run("xcrun", "stapler", "validate", app)
    run("spctl", "--assess", "--type", "execute", app)
    archive = args.output/f"collab-for-git-{version}-arm64.zip"
    run("ditto", "-c", "-k", "--keepParent", app, archive)
    (args.output/"collab-for-git.rb").write_text(cask(url, version, archive))


if __name__ == "__main__":
    main()
