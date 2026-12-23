"""Sign the release manifest and each distributable with the updater's Ed25519 key."""
import hashlib
import os
from pathlib import Path
import re
import sys

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat


def sign_release(directory, seed, public_key):
    key = Ed25519PrivateKey.from_private_bytes(seed)
    public = key.public_key()
    if public.public_bytes(Encoding.Raw, PublicFormat.Raw) != public_key:
        raise SystemExit("Signing key does not match the public key in Kite")
    packages = sorted(file for file in directory.iterdir()
                      if file.suffix in {".deb", ".AppImage", ".flatpak", ".zsync"})
    if not packages:
        raise SystemExit("No release artifacts")
    lines = []
    for package in packages:
        data = package.read_bytes()
        signature = key.sign(data)
        public.verify(signature, data)
        package.with_name(package.name + ".ed25519").write_bytes(signature)
        lines.append(f"{hashlib.sha256(data).hexdigest()}  {package.name}\n")
    manifest = "".join(lines).encode()
    signature = key.sign(manifest)
    public.verify(signature, manifest)
    (directory / "SHA256SUMS").write_bytes(manifest)
    (directory / "SHA256SUMS.ed25519").write_bytes(signature)


if __name__ == "__main__":
    header = Path("src/updater_logic.h").read_text()
    pinned = re.search(r'KITE_UPDATE_PUBLIC_KEY_HEX\s*=\s*"([0-9a-f]{64})"', header)
    seed = os.environ.get("KITE_SIGNING_SEED", "")
    if not re.fullmatch(r"[a-fA-F0-9]{64}", seed) or not pinned:
        raise SystemExit("Configure KITE_SIGNING_SEED and the matching pinned public key")
    sign_release(Path(sys.argv[1]), bytes.fromhex(seed), bytes.fromhex(pinned.group(1)))
