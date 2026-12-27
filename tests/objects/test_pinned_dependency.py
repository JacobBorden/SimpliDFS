# SPDX-License-Identifier: MIT
"""A rogue system header/library pair must never satisfy object-only builds."""
from pathlib import Path
import subprocess
import sys
import tempfile


def reject(cmake, source, root, archive, reason):
    build = root / reason.split()[0]
    build.mkdir()
    # These used to silently select unverified headers and archives.
    args = [cmake, str(source), "-DBUILD_TESTING=OFF", "-DSIMPLIDFS_OBJECT_ONLY=ON",
            "-DSODIUM_INCLUDE_DIRS=" + str(root), "-DSODIUM_LIBRARIES=" + str(root / "libsodium.a")]
    if archive:
        args.append("-DSIMPLIDFS_SODIUM_ARCHIVE=" + str(archive))
    result = subprocess.run(args, cwd=build, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=60)
    if result.returncode == 0 or reason not in result.stdout:
        raise RuntimeError(result.stdout)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        (directory / "sodium.h").touch()
        (directory / "libsodium.a").touch()
        source = Path(__file__).resolve().parents[2]
        reject(sys.argv[1], source, directory, None, "Set SIMPLIDFS_SODIUM_ARCHIVE")
        corrupted = directory / "libsodium-1.0.19.tar"
        corrupted.write_bytes(b"unverified")
        reject(sys.argv[1], source, directory, corrupted, "Unexpected libsodium archive SHA-256")
