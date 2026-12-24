#!/usr/bin/env python3
"""Issue an Urados publisher certificate from an existing encrypted root CA.

The root CA is never created, replaced, or copied. The caller supplies its
stable public certificate and encrypted private key. The generated package
chain contains only the publisher leaf; the root certificate belongs in the
device trust directory.
"""

from __future__ import annotations

import argparse
import getpass
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


REQUIRED_CIPHER_MARKERS = ("PBES2", "PBKDF2", "aes-256-cbc", "hmacWithSHA256")
MIN_RSA_BITS = 2048
MAX_RSA_BITS = 4096


def run(*args: str, input_data: bytes | None = None, quiet: bool = False) -> subprocess.CompletedProcess[bytes]:
    if not quiet:
        print("+", " ".join(args))
    return subprocess.run(args, input=input_data, check=True, stdout=subprocess.PIPE if quiet else None)


def subject_config(values: dict[str, str], path: Path) -> None:
    # OpenSSL config values are written as quoted strings. Reject control
    # characters so the requested identity cannot alter the config structure.
    for key, value in values.items():
        if any(ord(c) < 0x20 or c in "\r\n" for c in value):
            raise ValueError(f"invalid control character in {key}")
    lines = [
        "[ req ]",
        "prompt = no",
        "distinguished_name = distinguished_name",
        "[ distinguished_name ]",
    ]
    mapping = (("country", "C"), ("state", "ST"), ("locality", "L"),
               ("organization", "O"), ("organizational_unit", "OU"),
               ("common_name", "CN"), ("email", "emailAddress"))
    for key, openssl_key in mapping:
        if values.get(key):
            lines.append(f'{openssl_key} = {values[key]}')
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    os.chmod(path, 0o600)


def validate_root(openssl: str, root_key: Path, root_cert: Path, passphrase: bytes) -> None:
    pem = root_key.read_text(encoding="ascii", errors="replace")
    if "BEGIN ENCRYPTED PRIVATE KEY" not in pem:
        raise ValueError("root key must be an encrypted PKCS#8 private key")

    asn1 = subprocess.run(
        (openssl, "asn1parse", "-in", str(root_key), "-i"),
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    ).stdout
    missing = [marker for marker in REQUIRED_CIPHER_MARKERS if marker not in asn1]
    if missing:
        raise ValueError("root key must use PBKDF2/HMAC-SHA256 with AES-256-CBC; missing " + ", ".join(missing))

    run(openssl, "pkey", "-in", str(root_key), "-passin", "fd:0", "-noout", input_data=passphrase, quiet=True)
    details = run(openssl, "x509", "-in", str(root_cert), "-noout", "-text", quiet=True).stdout.decode()
    if "CA:TRUE" not in details or "Certificate Sign" not in details:
        raise ValueError("root certificate must be a CA with keyCertSign")
    if "Public Key Algorithm: rsaEncryption" not in details:
        raise ValueError("root certificate must use an RSA public key")
    key_match = re.search(r"Public-Key: \((\d+) bit\)", details)
    if not key_match or not MIN_RSA_BITS <= int(key_match.group(1)) <= MAX_RSA_BITS:
        raise ValueError(f"root certificate RSA key must be between {MIN_RSA_BITS} and {MAX_RSA_BITS} bits")
    run(openssl, "verify", "-CAfile", str(root_cert), str(root_cert), quiet=True)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Issue an Urados code-signing publisher certificate from an encrypted root CA"
    )
    parser.add_argument("--root-key", type=Path, required=True, help="existing AES-256-CBC encrypted PKCS#8 CA private key")
    parser.add_argument("--root-cert", type=Path, required=True, help="existing self-signed CA certificate")
    parser.add_argument("--out-dir", type=Path, default=Path("urados-certs"))
    parser.add_argument("--name", default="publisher", help="publisher file-name prefix")
    parser.add_argument("--country", required=True, help="publisher subject country, e.g. US")
    parser.add_argument("--state", required=True, help="publisher subject state or province")
    parser.add_argument("--locality", required=True, help="publisher subject locality")
    parser.add_argument("--organization", required=True, help="publisher subject organization")
    parser.add_argument("--organizational-unit", required=True, help="publisher subject organizational unit")
    parser.add_argument("--common-name", required=True, help="publisher subject common name")
    parser.add_argument("--email", required=True, help="publisher subject email address")
    parser.add_argument("--days", type=int, default=825, help="publisher certificate validity period")
    parser.add_argument("--bits", type=int, default=3072, help="publisher RSA key size")
    parser.add_argument("--root-passphrase", help="root passphrase; omitted means prompt securely")
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--urdev", help="urdev executable used to create the CSR")
    args = parser.parse_args()

    if not args.name or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-" for c in args.name):
        parser.error("--name may contain only letters, digits, underscore, and hyphen")
    if args.days < 1 or args.days > 36500:
        parser.error("--days must be between 1 and 36500")
    if not MIN_RSA_BITS <= args.bits <= MAX_RSA_BITS:
        parser.error(f"--bits must be between {MIN_RSA_BITS} and {MAX_RSA_BITS}")
    if shutil.which(args.openssl) is None:
        parser.error(f"OpenSSL executable not found: {args.openssl}")
    if args.urdev and shutil.which(args.urdev) is None and not Path(args.urdev).is_file():
        parser.error(f"urdev executable not found: {args.urdev}")

    root_key = args.root_key.expanduser().resolve()
    root_cert = args.root_cert.expanduser().resolve()
    if not root_key.is_file() or not root_cert.is_file():
        parser.error("--root-key and --root-cert must name existing files")
    passphrase = (args.root_passphrase.encode() if args.root_passphrase is not None
                  else getpass.getpass("Root CA key passphrase: ").encode())
    if not passphrase:
        parser.error("root passphrase must not be empty")

    try:
        validate_root(args.openssl, root_key, root_cert, passphrase)
    except (subprocess.CalledProcessError, ValueError) as exc:
        parser.error(f"root CA validation failed: {exc}")

    out = args.out_dir.expanduser().resolve()
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(out, 0o700)
    pub_key = out / f"{args.name}-private.pem"
    csr = out / f"{args.name}.csr"
    signing_crt = out / f"{args.name}-signing.crt"
    chain = out / f"{args.name}-chain.pem"
    subject = {
        "country": args.country, "state": args.state, "locality": args.locality,
        "organization": args.organization, "organizational_unit": args.organizational_unit,
        "common_name": args.common_name, "email": args.email,
    }

    with tempfile.TemporaryDirectory(prefix="urados-cert-") as tmp:
        tmpdir = Path(tmp)
        pub_ext = tmpdir / "publisher.ext"
        serial = tmpdir / "publisher.srl"
        pub_ext.write_text(
            "basicConstraints = critical,CA:FALSE\n"
            "keyUsage = critical,digitalSignature\n"
            "extendedKeyUsage = codeSigning\n"
            "subjectKeyIdentifier = hash\n"
            "authorityKeyIdentifier = keyid,issuer\n",
            encoding="utf-8",
        )
        run(args.openssl, "genpkey", "-algorithm", "RSA", "-pkeyopt", f"rsa_keygen_bits:{args.bits}", "-out", str(pub_key))
        os.chmod(pub_key, 0o600)
        if args.urdev:
            run(
                args.urdev, "csr", str(pub_key), str(csr),
                "--country", args.country, "--state", args.state, "--locality", args.locality,
                "--organization", args.organization, "--organizational-unit", args.organizational_unit,
                "--common-name", args.common_name, "--email", args.email,
            )
        else:
            csr_config = tmpdir / "publisher.cnf"
            subject_config(subject, csr_config)
            run(args.openssl, "req", "-new", "-sha256", "-key", str(pub_key), "-out", str(csr), "-config", str(csr_config))
        os.chmod(csr, 0o644)
        run(
            args.openssl, "x509", "-req", "-sha256", "-in", str(csr), "-CA", str(root_cert),
            "-CAkey", str(root_key), "-passin", "fd:0", "-CAserial", str(serial), "-CAcreateserial",
            "-out", str(signing_crt), "-days", str(args.days), "-extfile", str(pub_ext),
            input_data=passphrase,
        )
        os.chmod(signing_crt, 0o644)
        chain.write_bytes(signing_crt.read_bytes())
        os.chmod(chain, 0o644)

    run(args.openssl, "verify", "-CAfile", str(root_cert), str(signing_crt))
    print()
    print(f"Used existing trusted root: {root_cert}")
    print(f"Wrote publisher credentials to {out}")
    print(f"Use this private key with urdev/pyappc: {pub_key}")
    print(f"Use this package chain with --cert: {chain}")
    print("The root CA key was not copied or changed.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except subprocess.CalledProcessError as exc:
        print(f"certificate generation failed with exit status {exc.returncode}", file=sys.stderr)
        raise SystemExit(exc.returncode)
