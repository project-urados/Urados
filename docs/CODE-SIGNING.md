# X.509 package signing

Urados supports publisher certificates for package signatures. This is code signing, not TLS: the leaf certificate must have `digitalSignature` key usage and the `codeSigning` extended key usage. RSA keys of at least 2048 bits, EC keys of at least 256 bits, and Ed25519 keys are supported for package signatures.

## Security model

A publisher creates and keeps its private key on its own computer. Only a CSR is sent to the CA for approval. The CA returns the signed publisher certificate (and any intermediate certificates); the private key is never sent to Urados, the CA operator, or an installation device. The CA signing key should be kept offline or in a dedicated CA/HSM environment and must not be installed in the package manager.

The device administrator installs only the public self-signed CA root certificate in `/etc/urados/keys/` as a PEM `.crt` file. Every package must contain the publisher's leaf certificate followed by any intermediate certificates in `SIGNER_CERTS.pem`; do not include the root certificate. The complete chain file is included in the signed package digest, so changing or replacing it invalidates the package signature. `urpkg` verifies the certificate path to an installed root, certificate validity dates, the code-signing EKU and digital-signature key usage, then verifies the package signature. The certificate chain is metadata and is not extracted as application content.

Certificate validity is checked when `urpkg verify`, `install`, or `start` runs. There is no trusted timestamp or OCSP/CRL support yet: the publisher certificate must still be valid each time an installed package is verified, and individual publisher-certificate revocation is not currently enforced. Removing/replacing a root invalidates every publisher chain issued under it, not just one publisher. Treat this as an initial certificate-verification implementation; add and distribute a revocation mechanism before relying on individual publisher revocation in production.

## Publisher workflow

Generate a private key locally. For example, to create an encrypted 3072-bit RSA key:

```sh
openssl genpkey -algorithm RSA -aes-256-cbc \
  -pkeyopt rsa_keygen_bits:3072 -out company-private.pem
```

Create a CSR using `urdev` (OpenSSL will prompt for the private-key passphrase if the key is encrypted). The subject is descriptive metadata; it does not grant trust:

```sh
urdev csr company-private.pem company.csr \
  --country US \
  --state California \
  --locality San Francisco \
  --organization "Example Company" \
  --organizational-unit "Desktop Apps" \
  --common-name "Example Publisher" \
  --email developer@example.com
openssl req -in company.csr -verify -noout
```

Send **only** `company.csr` to the CA operator using the organization's approved process. Verify the certificate returned by the CA before use. The returned leaf certificate must be issued for code signing, not TLS/web-server authentication. For a chain with an intermediate, concatenate the leaf first, then the intermediate(s):

```sh
cat company-signing.crt issuing-intermediate.crt > company-chain.pem
```

Sign the project locally. The private key is read only by `urdev` on the publisher's machine; the package carries the public certificate chain:

```sh
urdev pack ./my-app my-app.zip \
  --key company-private.pem --cert company-chain.pem
```

The private key is not copied into the ZIP. The first PEM certificate in the chain must correspond to the supplied private key.

### Directly issued by the trusted root

An intermediate CA is optional. For a small development installation, the
trusted Urados root can issue the publisher leaf directly. The package still
must contain the **leaf** certificate, not the root certificate:

```ini
# publisher-ext.cnf
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature
extendedKeyUsage = codeSigning
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid,issuer
```

```sh
openssl x509 -req -in company.csr \
  -CA urados-root.crt -CAkey urados-root.key -CAcreateserial \
  -out company-signing.crt -days 180 -sha256 \
  -extfile publisher-ext.cnf

urdev pack ./my-app my-app.zip \
  --key company-private.pem --cert company-signing.crt
```

Install only `urados-root.crt` on the device. Do not install or distribute
`urados-root.key`. `urdev pack` correctly rejects the root certificate itself:
the root is a trust anchor and is allowed to sign publisher leaves, but it is
not allowed to sign packages directly as a CA certificate.

### Development certificate helper

For local Urados and PyApp development, the repository includes a Python 3
helper that issues a publisher certificate from an existing, stable root CA.
It never creates, replaces, or copies the root CA. The root private key must
be an encrypted PKCS#8 key using PBKDF2/HMAC-SHA256 and AES-256-CBC:

```sh
python3 tools/make_urados_certs.py \
  --root-key ./ca/urados-root-encrypted.key \
  --root-cert ./ca/urados-root.crt \
  --out-dir ./urados-certs --name pyapp \
  --country US --state California --locality "San Francisco" \
  --organization "Example Company" \
  --organizational-unit "PyApp Publishers" \
  --common-name "Example PyApp Publisher" \
  --email developer@example.com \
  --urdev ./pkg_mgr/build/urdev
```

The root certificate remains the stable trust anchor installed in the device
trust directory. The helper writes `pyapp-private.pem` for `urdev pack` or
`pyappc`, and the leaf-only `pyapp-chain.pem` for the package's `--cert`
argument. It also writes the CSR and leaf certificate for inspection. The
root passphrase is prompted securely unless `--root-passphrase` is explicitly
provided for automation; it is never placed in an OpenSSL command-line
argument. The generated publisher key is unencrypted for direct use by the
local build tool and is written with mode `0600`. Both the root and publisher
keys must be RSA keys from 2048 through 4096 bits; the helper defaults to
3072-bit publisher keys. When `--urdev` is supplied,
the helper uses `urdev csr` to create the CSR with the exact subject fields;
OpenSSL then uses the existing root CA to sign that CSR. `urdev` does not act
as a CA and does not sign certificates itself.

For example:

```sh
pyapp/build/pyappc build ./my-python-app my-python-app.zip \
  --name my-python-app --version 1.0.0 \
  --key ./urados-certs/pyapp-private.pem \
  --cert ./urados-certs/pyapp-chain.pem
```

## CA operator workflow

Review and approve the CSR according to your enrollment policy. Keep the CA private key in a controlled offline signing environment. Issue a publisher leaf certificate with a short, policy-appropriate lifetime and these extensions:

```ini
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature
extendedKeyUsage = codeSigning
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid,issuer
```

For example, with an RSA/ECDSA CA key and OpenSSL, save those extensions as `publisher-ext.cnf` and sign the approved CSR in the protected CA environment:

```sh
openssl x509 -req -in company.csr \
  -CA urados-root.crt -CAkey urados-root.key -CAcreateserial \
  -out company-signing.crt -days 180 -sha256 \
  -extfile publisher-ext.cnf
```

Do not copy `urados-root.key` to a package build host or device. Protect and back up the CA key separately; the `.crt` public root can be distributed freely.

## Device administrator workflow

Install the public root as a trusted root, not the CA private key:

```sh
sudo install -d -m 0755 /etc/urados/keys
sudo install -m 0644 urados-root.crt /etc/urados/keys/urados-root.crt
```

Then verify a package before installation:

```sh
urpkg verify my-app.zip
```

The `--keys DIR` option selects the trust directory. Its `.crt` files must each contain exactly one complete PEM-encoded self-signed CA certificate with `CA:TRUE` and `keyCertSign`. Raw public-key files are not trust anchors; malformed or extra certificates in a root file are rejected. Keep this directory administrator-controlled. There is no raw-key or unsigned-package compatibility mode: all packages require `SIGNER_CERTS.pem` and a chain to an installed CA root. Chains are limited to 16 certificates; archives and aggregate uncompressed content are each limited to 1 GiB, with individual payload files limited to 256 MiB.

## Package signature format (APK/JAR-style, SHA-256)

Packages use the same metadata layout as Android APK signing (JAR manifest
signing), restricted to SHA-256. SHA-1 digests (`SHA1-Digest`,
`SHA1-Digest-Manifest`) and Android-specific headers such as
`X-Android-APK-Signed` are rejected.

- `META-INF/MANIFEST.MF` has a main section (`Manifest-Version: 1.0`,
  `Created-By`), then one section per file in the package except `META-INF/`:
  `Name: <path>` and `SHA-256-Digest: <base64 SHA-256 of the file>`. The files
  covered are `manifest.xml`, `SIGNER_CERTS.pem` and every `app/` payload file.
- `META-INF/CERT.SF` has a main section (`Signature-Version: 1.0`,
  `Created-By`, `SHA-256-Digest-Manifest: <base64 SHA-256 of the whole
  MANIFEST.MF file>`), then one section per MANIFEST.MF section with `Name` and
  `SHA-256-Digest` set to the base64 SHA-256 of that exact section, including
  its trailing blank line.
- `META-INF/CERT.SIG` is the publisher signature over the exact bytes of
  CERT.SF. Its signer chain in `SIGNER_CERTS.pem` must validate to an installed
  root.

`urpkg` checks CERT.SIG first, then CERT.SF against MANIFEST.MF, then
MANIFEST.MF against every file. Headers longer than 72 bytes continue on lines
that start with one space. Unknown headers, missing or extra entries, and any
digest mismatch reject the package.
