# SQLite3 and ctypes PyApp

This example is compiled by the C `pyappc` tool. It deliberately uses only
Python's standard-library `sqlite3` and `ctypes` modules, so it tests both the
SQLite extension and native-library loading available in the target Python 3.

Build it after creating a publisher key and certificate chain:

```sh
make pyapp
pyapp/build/pyappc build pyapp/examples/sqlite-ctypes sqlite-ctypes.zip \
  --name sqlite-ctypes --version 1.0.0 \
  --key publisher-private.pem --cert publisher-chain.pem \
  --urdev pkg_mgr/build/urdev
```

The example's `pyapp.conf` contains `SQLiteCtypes.pyz=py/*`. `pyappc` packs
the selected files into a compressed, executable `SQLiteCtypes.pyz` containing
`.py` source files, copies `lib/` into the package payload, and asks `urdev pack` to
sign the resulting package. The manifest entry is `apps/SQLiteCtypes.pyz`; no
`start.sh` or Python source files are included. At start, `urpkg` runs the
`.pyz` with the device Python 3 as `python3 -I -B`, so the target device must
provide `/urados/bin/python3`, or be configured with `urpkg --python PATH`.
