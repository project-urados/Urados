#!/usr/bin/env python3
"""Check a compiled Urados policy against the access rules in selinux/README.md.

Usage: verify_policy.py <policy.NN>

Loads a binary policy (from `semodule_expand` of the linked base + urados)
and checks, for every user-app slot and every system-app slot:

  * the slot can execute and read its own payload and entrypoint, and read
    and write its own data home;
  * it has no access at all to any other slot's payload, entrypoint, or data;
  * a user app can never write its payload, entrypoint or data-execute its
    data home, and can never write the trust roots, package store, or /run/app;
  * a system app can never write its own payload or entrypoint, and can never
    write /run/app, and it cannot execute another slot's payload or data;
  * urpkg_t can enter every slot's entrypoint through a type transition.

Exit status is 0 when every assertion holds, 1 otherwise. Neverallow rules are
enforced by the linker; this script adds the positive grants and the
cross-slot denials that a plain `allow` search would miss.
"""

import sys

import setools
import setools.exception

USER_SLOTS = 32
SYS_SLOTS = 8


def user(n):
    s = f"{n:02d}"
    return dict(dom=f"urados_app_{s}_t", code=f"urados_app_code_{s}_t",
                exe=f"urados_app_exec_{s}_t", data=f"urados_app_data_{s}_t")


def sysapp(n):
    s = f"{n:02d}"
    return dict(dom=f"urados_sysapp_{s}_t", code=f"urados_sysapp_code_{s}_t",
                exe=f"urados_sysapp_exec_{s}_t",
                data=f"urados_sysapp_data_{s}_t")


class Checker:
    """Answers allow/transition queries from one pre-built index.

    setools re-walks the attribute-expanded policy on every query, which is far
    too slow for thousands of checks. Rules are indexed once here instead.
    Rules may name an attribute (for example urados_app_domain) as source or
    target, so a query on a concrete type also matches the attributes it has.
    """

    def __init__(self, policy):
        self.policy = policy
        self.failures = []
        self.checks = 0
        self.allow = {}
        self.trans = {}
        self._closure = {}
        for r in policy.terules():
            rt = str(r.ruletype)
            if rt == "allow":
                key = (str(r.source), str(r.target), str(r.tclass))
                self.allow.setdefault(key, set()).update(str(x) for x in r.perms)
            elif rt == "type_transition":
                key = (str(r.source), str(r.target), str(r.tclass))
                self.trans[key] = str(r.default)

    def closure(self, name):
        """The type itself plus every attribute it belongs to."""
        if name not in self._closure:
            names = {name}
            try:
                names |= {str(a) for a in self.policy.lookup_type(name).attributes()}
            except setools.exception.InvalidType:
                pass  # an attribute name, or an unknown name
            self._closure[name] = names
        return self._closure[name]

    def granted(self, src, tgt, tclass, perms):
        got = set()
        for s in self.closure(src):
            for t in self.closure(tgt):
                got |= self.allow.get((s, t, tclass), set())
        return got & set(perms)

    def expect(self, label, src, tgt, tclass, perms, should_allow):
        self.checks += 1
        got = self.granted(src, tgt, tclass, perms)
        if should_allow:
            missing = set(perms) - got
            if missing:
                self.failures.append(
                    f"{label}: missing {sorted(missing)} "
                    f"({src} -> {tgt}:{tclass})")
        elif got:
            self.failures.append(
                f"{label}: forbidden {sorted(got)} "
                f"({src} -> {tgt}:{tclass})")

    def check_transition(self, src, exe, dom):
        self.checks += 1
        if self.trans.get((src, exe, "process")) != dom:
            self.failures.append(
                f"transition {src} + {exe}:process -> {dom} is missing")


def check_user_slot(c, n):
    m = user(n)
    dom, code, exe, data = m["dom"], m["code"], m["exe"], m["data"]
    lbl = f"user slot {n:02d}"
    # Positive grants.
    c.expect(f"{lbl} enter own entrypoint", dom, exe, "file", ["entrypoint"], True)
    c.expect(f"{lbl} execute own payload", dom, code, "file", ["execute"], True)
    c.expect(f"{lbl} execute own entrypoint", dom, exe, "file", ["execute"], True)
    c.expect(f"{lbl} read own payload", dom, code, "file", ["read"], True)
    c.expect(f"{lbl} read/write own data", dom, data, "file",
             ["read", "write"], True)
    c.check_transition("urpkg_t", exe, dom)
    # No code writes, ever.
    c.expect(f"{lbl} write own payload", dom, code, "file", ["write"], False)
    c.expect(f"{lbl} write own entrypoint", dom, exe, "file", ["write"], False)
    # Own data is never executed.
    c.expect(f"{lbl} execute own data", dom, data, "file", ["execute"], False)
    # Other slots: no access at all.
    for j in range(1, USER_SLOTS + 1):
        if j == n:
            continue
        o = user(j)
        for tgt in (o["code"], o["exe"], o["data"]):
            c.expect(f"{lbl} access to user slot {j:02d} {tgt}", dom, tgt,
                     "file", ["read", "write", "execute", "entrypoint"], False)
    for j in range(1, SYS_SLOTS + 1):
        o = sysapp(j)
        for tgt in (o["code"], o["exe"], o["data"]):
            c.expect(f"{lbl} access to system slot {j:02d} {tgt}", dom, tgt,
                     "file", ["read", "write", "execute", "entrypoint"], False)
    # Trust roots, package store, and runtime parent: none.
    for tgt in ("urados_keys_t", "urados_system_keys_t", "urados_pkg_t",
                "urados_pkg_lock_t"):
        c.expect(f"{lbl} access to {tgt}", dom, tgt, "file",
                 ["read", "write", "execute"], False)
    c.expect(f"{lbl} write /run/app", dom, "urados_run_t", "dir",
             ["write", "create", "add_name", "remove_name"], False)
    # Shared user binaries may be executed, never written.
    c.expect(f"{lbl} execute user PATH bin", dom, "urados_user_bin_t", "file",
             ["execute"], True)
    c.expect(f"{lbl} write user PATH bin", dom, "urados_user_bin_t", "file",
             ["write"], False)


def check_sys_slot(c, n):
    m = sysapp(n)
    dom, code, exe, data = m["dom"], m["code"], m["exe"], m["data"]
    lbl = f"system slot {n:02d}"
    c.expect(f"{lbl} enter own entrypoint", dom, exe, "file", ["entrypoint"], True)
    c.expect(f"{lbl} execute own payload", dom, code, "file", ["execute"], True)
    c.expect(f"{lbl} execute own data", dom, data, "file", ["execute"], True)
    c.expect(f"{lbl} read/write own data", dom, data, "file",
             ["read", "write"], True)
    c.check_transition("urpkg_t", exe, dom)
    # Own payload and entrypoint are immutable.
    c.expect(f"{lbl} write own payload", dom, code, "file", ["write"], False)
    c.expect(f"{lbl} write own entrypoint", dom, exe, "file", ["write"], False)
    c.expect(f"{lbl} write own payload dir", dom, code, "dir",
             ["write", "add_name", "remove_name"], False)
    # Runtime parent: traverse/read only.
    c.expect(f"{lbl} write /run/app", dom, "urados_run_t", "dir",
             ["write", "create", "add_name", "remove_name"], False)
    # System apps modify files anywhere else, including other apps' data.
    c.expect(f"{lbl} write /etc", dom, "etc_t", "file", ["write"], True)
    c.expect(f"{lbl} write other data", dom, "urados_app_data_01_t", "file",
             ["write"], True)
    # ... but never execute another slot's payload or data.
    for j in range(1, USER_SLOTS + 1):
        o = user(j)
        for tgt in (o["code"], o["exe"], o["data"]):
            c.expect(f"{lbl} execute user slot {j:02d} {tgt}", dom, tgt,
                     "file", ["execute", "entrypoint"], False)
    for j in range(1, SYS_SLOTS + 1):
        if j == n:
            continue
        o = sysapp(j)
        for tgt in (o["code"], o["exe"], o["data"]):
            c.expect(f"{lbl} execute system slot {j:02d} {tgt}", dom, tgt,
                     "file", ["execute", "entrypoint"], False)
    # Own data homes: no execute of other slots' data (covered above).


def check_manager(c):
    lbl = "urpkg_t"
    c.expect(f"{lbl} write payload store", "urpkg_t", "urados_pkg_t", "file",
             ["write"], True)
    c.expect(f"{lbl} write trust root", "urpkg_t", "urados_keys_t", "file",
             ["write"], False)
    c.expect(f"{lbl} write system trust root", "urpkg_t",
             "urados_system_keys_t", "file", ["write"], False)
    # The trust roots never change type to any app-usable type.
    c.expect("urados_app_domain read package store", "urados_app_01_t",
             "urados_pkg_t", "file", ["read"], False)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    policy = setools.SELinuxPolicy(sys.argv[1])
    c = Checker(policy)  # one index pass
    for n in range(1, USER_SLOTS + 1):
        check_user_slot(c, n)
    for n in range(1, SYS_SLOTS + 1):
        check_sys_slot(c, n)
    check_manager(c)
    if c.failures:
        print(f"verify_policy: {len(c.failures)} of {c.checks} checks FAILED")
        for f in c.failures[:50]:
            print("  -", f)
        sys.exit(1)
    print(f"verify_policy: all {c.checks} checks passed "
          f"({USER_SLOTS} user + {SYS_SLOTS} system slots)")


if __name__ == "__main__":
    main()
