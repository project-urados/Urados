import ctypes
import ctypes.util
import sqlite3

from checks import compiler_group_loaded


def main():
    con = sqlite3.connect(":memory:")
    con.execute("create table checks (name text, value text)")
    con.execute("insert into checks values (?, ?)", ("sqlite3", sqlite3.sqlite_version))
    row = con.execute("select name, value from checks").fetchone()
    lib = ctypes.util.find_library("c")
    if not lib:
        raise RuntimeError("ctypes could not find libc")
    libc = ctypes.CDLL(lib)
    libc.getpid.restype = ctypes.c_int
    if not compiler_group_loaded():
        raise RuntimeError("lib bundle was not loaded")
    print("sqlite3=%s ctypes=%s pid=%d" % (row[1], lib, libc.getpid()))
    con.close()


if __name__ == "__main__":
    main()
