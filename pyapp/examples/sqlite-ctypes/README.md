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

The compiler generates `start.sh`, compiles all modules from `py/` and `lib/`
into `app/pyapp/bundle.pyc`, and asks `urdev pack` to sign the resulting
package. Python source files are not included in the package.
