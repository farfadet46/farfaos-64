# Root certificates (HTTPS)

`mozilla-roots.pem` is the Mozilla CA certificate store, as packaged by
Ubuntu's `ca-certificates` 20261130ubuntu0.24.04.1
(`/usr/share/ca-certificates/mozilla/*.crt`, concatenated). It is
distributed under the Mozilla Public License 2.0.

At build time `tools/farfaos/gen_ca_roots.py` turns it into DER and
`build/generated/ca_roots.c`, which the kernel TLS client
(`src/kernel/net/tls.c`) uses to check the certificates of HTTPS sites.

To update: replace the file with a newer store (same format: PEM
certificates one after the other) and rebuild.
