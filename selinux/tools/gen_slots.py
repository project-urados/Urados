#!/usr/bin/env python3
"""Generate the per-app slot section of selinux/urados.te.

SELinux cannot tell two apps apart when they share a type, and this module
does not depend on MLS categories. Instead the policy ships a fixed pool of
slots. urpkg assigns each installed app one slot and labels that app's files
with the slot's types:

  user app slot NN    urados_app_NN_t           process domain (no privilege)
                      urados_app_code_NN_t      extracted payload dir/files
                      urados_app_exec_NN_t      manifest entrypoint file
                      urados_app_data_NN_t      /data/app/<app>/data

  system app slot NN  urados_sysapp_NN_t        process domain (root)
                      urados_sysapp_code_NN_t   extracted payload dir/files
                      urados_sysapp_exec_NN_t   manifest entrypoint file
                      urados_sysapp_data_NN_t   /data/app/<app>/data

The generated text sits between the BEGIN/END markers in urados.te and is
rewritten by this script. Run `python3 tools/gen_slots.py` after changing the
slot counts or any rule here; `--check` exits non-zero when urados.te is out
of date (`make check` runs it).

Access model (the rules this section enforces):

  User app NN (urados_app_NN_t)
    * executes only its own code/entrypoint and the shared user binaries
      (urados_user_bin_t, its PATH folder), plus read-only system libraries;
    * reads and executes its own code, never writes it;
    * reads and writes only its own data home, never executes it;
    * cannot read, write or execute any other app's code or data.

  System app NN (urados_sysapp_NN_t)
    * executes only its own code/entrypoint, its own data home, the shared
      user and system binaries (its PATH folders), plus system libraries;
    * modifies any labelled file except its own code and entrypoint;
    * cannot write, relabel into or out of, or mount over its own code, and
      cannot change the /run/app parent that holds that code directory.
"""

import argparse
import pathlib
import sys

USER_SLOTS = 32
SYS_SLOTS = 8

BEGIN = "# BEGIN GENERATED SLOTS (tools/gen_slots.py; do not edit by hand)"
END = "# END GENERATED SLOTS"

# Permission sets. Defined once so user and system slots cannot drift apart.
CODE_DIR_R = "{ read search getattr open }"
CODE_FILE_RX = "{ read execute execute_no_trans open getattr map ioctl lock }"
CODE_LNK_R = "{ read getattr }"
ENTRY = "{ entrypoint }"
DATA_DIR = ("{ read write create add_name remove_name rename rmdir reparent "
            "unlink getattr setattr search open }")
DATA_FILE = ("{ read write create append unlink rename getattr setattr open "
             "ioctl lock map }")
DATA_LNK = "{ read create unlink rename getattr setattr }"
DATA_SPECIAL = "{ read write create append unlink getattr setattr open }"
DATA_EXEC_OWN = "{ execute execute_no_trans map }"

# System app write sets: every labelled object except its own code/entrypoint.
SYS_FILE_W = ("{ read write create append unlink rename getattr setattr open "
              "ioctl lock map relabelfrom relabelto }")
SYS_DIR_W = ("{ read write create add_name remove_name rename rmdir reparent "
             "unlink getattr setattr search open relabelfrom relabelto }")
SYS_SPECIAL_W = ("{ read write create append unlink rename getattr setattr "
                 "open relabelfrom relabelto }")

# Shared binaries on the PATH folders an app is given. Execute in its own
# domain (no transition), read-only: no write, no relabel.
BIN_RX_FILE = "{ read execute execute_no_trans open getattr map ioctl }"
BIN_RX_DIR = "{ read search getattr open }"
BIN_LNK_R = "{ read getattr }"


def _pad(title):
    return f"# -- {title} " + "-" * max(1, 66 - len(title))


def _slot(n):
    return f"{n:02d}"


def user_names(n):
    s = _slot(n)
    return dict(dom=f"urados_app_{s}_t", code=f"urados_app_code_{s}_t",
                exe=f"urados_app_exec_{s}_t", data=f"urados_app_data_{s}_t")


def sys_names(n):
    s = _slot(n)
    return dict(dom=f"urados_sysapp_{s}_t", code=f"urados_sysapp_code_{s}_t",
                exe=f"urados_sysapp_exec_{s}_t",
                data=f"urados_sysapp_data_{s}_t")


def types(m, domain_attr):
    return [
        f"type {m['dom']}, {domain_attr}, domain;",
        f"type {m['code']}, file_type, urados_code_type;",
        f"type {m['exe']}, file_type, urados_code_type, urados_exec_type;",
        f"type {m['data']}, file_type, urados_data_type;",
    ]


def user_allows(m):
    dom, code, exe, data = m["dom"], m["code"], m["exe"], m["data"]
    return [
        # Transition: urpkg_t execs the entrypoint and the child becomes dom.
        f"type_transition urpkg_t {exe}:process {dom};",
        f"allow urpkg_t {dom}:process transition;",
        f"allow {dom} urpkg_t:process sigchld;",
        f"allow {dom} {exe}:file {ENTRY};",
        f"allow {dom} {exe}:file {CODE_FILE_RX};",
        f"allow {dom} {code}:dir {CODE_DIR_R};",
        f"allow {dom} {code}:file {CODE_FILE_RX};",
        f"allow {dom} {code}:lnk_file {CODE_LNK_R};",
        f"allow {dom} {data}:dir {DATA_DIR};",
        f"allow {dom} {data}:file {DATA_FILE};",
        f"allow {dom} {data}:lnk_file {DATA_LNK};",
        f"allow {dom} {data}:fifo_file {DATA_SPECIAL};",
        f"allow {dom} {data}:sock_file {DATA_SPECIAL};",
    ]


def user_neverallows(m):
    dom, code, exe, data = m["dom"], m["code"], m["exe"], m["data"]
    other_code = f"{{ urados_code_type -{code} -{exe} }}"
    other_data = f"{{ urados_data_type -{data} }}"
    return [
        # Other apps' payloads: no read, no execute, no traversal.
        f"neverallow {dom} {other_code}:file "
        "{ read execute execute_no_trans entrypoint map open getattr };",
        f"neverallow {dom} {other_code}:dir "
        "{ read search open getattr };",
        # Other apps' data (user or system), in any form.
        f"neverallow {dom} {other_data}:file "
        "{ read write create append unlink rename execute execute_no_trans "
        "entrypoint map open getattr setattr };",
        f"neverallow {dom} {other_data}:dir "
        "{ read write search open create add_name remove_name rename rmdir "
        "reparent unlink getattr setattr };",
        # A user app never changes its own payload or entrypoint (it may read
        # and execute them only).
        f"neverallow {dom} {{ {code} {exe} }}:file "
        "{ write create append unlink rename setattr relabelfrom relabelto };",
        f"neverallow {dom} {code}:dir "
        "{ write create add_name remove_name rename rmdir reparent unlink "
        "setattr relabelfrom relabelto mounton };",
        # Own data is never executed by a user app, whether directly, as an
        # entrypoint, or mapped executable.
        f"neverallow {dom} {data}:file "
        "{ execute execute_no_trans entrypoint };",
        # Program execution only from the own payload and the user PATH folder.
        f"neverallow {dom} {{ file_type -{code} -{exe} -urados_user_bin_t "
        "-urados_lib_type }:file { execute execute_no_trans entrypoint };",
        # Libraries are mapped, never run as programs.
        f"neverallow {dom} urados_lib_type:file { '{ entrypoint execute_no_trans }' };",
    ]


def sys_allows(m):
    dom, code, exe, data = m["dom"], m["code"], m["exe"], m["data"]
    return [
        f"type_transition urpkg_t {exe}:process {dom};",
        f"allow urpkg_t {dom}:process transition;",
        f"allow {dom} urpkg_t:process sigchld;",
        f"allow {dom} {exe}:file {ENTRY};",
        f"allow {dom} {exe}:file {CODE_FILE_RX};",
        f"allow {dom} {code}:dir {CODE_DIR_R};",
        f"allow {dom} {code}:file {CODE_FILE_RX};",
        f"allow {dom} {code}:lnk_file {CODE_LNK_R};",
        # System apps modify any file, so they carry the base's capability
        # attributes that gate writes to shadow and binary-policy types.
        f"typeattribute {dom} can_read_shadow_passwords, "
        "can_write_shadow_passwords, can_relabelto_shadow_passwords, "
        "can_relabelto_binary_policy;",
        # Execute from its own data home (system apps only).
        f"allow {dom} {data}:file {DATA_EXEC_OWN};",
        # Modify everything labelled except its own code and entrypoint.
        f"allow {dom} {{ file_type -{code} -{exe} -urados_run_t }}:file {SYS_FILE_W};",
        f"allow {dom} {{ file_type -{code} -{exe} -urados_run_t }}:dir {SYS_DIR_W};",
        f"allow {dom} {{ file_type -{code} -{exe} -urados_run_t }}:lnk_file {SYS_SPECIAL_W};",
        f"allow {dom} {{ file_type -{code} -{exe} -urados_run_t }}:fifo_file {SYS_SPECIAL_W};",
        f"allow {dom} {{ file_type -{code} -{exe} -urados_run_t }}:sock_file {SYS_SPECIAL_W};",
        f"allow {dom} {{ file_type -{code} -{exe} -urados_run_t }}:chr_file {SYS_SPECIAL_W};",
        # Read the /run/app parent to reach its own entry; never change it.
        f"allow {dom} urados_run_t:dir {CODE_DIR_R};",
    ]


def sys_neverallows(m):
    dom, code, exe, data = m["dom"], m["code"], m["exe"], m["data"]
    # Execute is allowed only on own code/entrypoint/data and the shared
    # binaries/libraries; everything else in file_type is forbidden.
    off_limits = (f"{{ file_type -{code} -{exe} -{data} -urados_lib_type "
                  "-urados_user_bin_t -urados_system_bin_t }")
    return [
        # Own code and entrypoint are immutable to the system app: no writes,
        # no relabel in or out, no mount over the directory.
        f"neverallow {dom} {{ {code} {exe} }}:file "
        "{ write create append unlink rename setattr relabelfrom relabelto };",
        f"neverallow {dom} {code}:dir "
        "{ write create add_name remove_name rename rmdir reparent unlink "
        "setattr relabelfrom relabelto mounton };",
        # Execute only the allowed sets.
        f"neverallow {dom} {off_limits}:file "
        "{ execute execute_no_trans entrypoint };",
    ]


def section(title, lines):
    return [_pad(title)] + lines + [""]


def render():
    out = [BEGIN,
           "# Per-app slot types. urpkg assigns one slot to each installed app",
           "# and labels that app's objects with the slot's types. See",
           "# tools/gen_slots.py and README.md.",
           ""]
    for n in range(1, USER_SLOTS + 1):
        m = user_names(n)
        out += section(f"user app slot {_slot(n)} types",
                       types(m, "urados_app_domain"))
    for n in range(1, SYS_SLOTS + 1):
        m = sys_names(n)
        out += section(f"system app slot {_slot(n)} types",
                       types(m, "urados_sysapp_domain"))
    for n in range(1, USER_SLOTS + 1):
        out += section(f"user app slot {_slot(n)} allows",
                       user_allows(user_names(n)))
    for n in range(1, SYS_SLOTS + 1):
        out += section(f"system app slot {_slot(n)} allows",
                       sys_allows(sys_names(n)))
    for n in range(1, USER_SLOTS + 1):
        out += section(f"user app slot {_slot(n)} neverallows",
                       user_neverallows(user_names(n)))
    for n in range(1, SYS_SLOTS + 1):
        out += section(f"system app slot {_slot(n)} neverallows",
                       sys_neverallows(sys_names(n)))
    out.append(END)
    return "\n".join(out) + "\n"


def splice(te_text, block):
    if te_text.count(BEGIN) != 1 or te_text.count(END) != 1:
        sys.exit("gen_slots: expected exactly one BEGIN and one END marker "
                 "in urados.te")
    start = te_text.index(BEGIN)
    end = te_text.index(END) + len(END) + 1  # include trailing newline
    return te_text[:start] + block + te_text[end:]


def main():
    here = pathlib.Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description="Generate the Urados per-app slots.")
    ap.add_argument("--te", default=str(here / "urados.te"))
    ap.add_argument("--check", action="store_true",
                    help="exit 1 if urados.te is out of date instead of writing")
    args = ap.parse_args()

    te = pathlib.Path(args.te)
    current = te.read_text()
    updated = splice(current, render())
    if args.check:
        if current != updated:
            sys.exit(f"gen_slots: {te} is out of date; run "
                     "`python3 tools/gen_slots.py`")
        print(f"gen_slots: {te} is up to date "
              f"({USER_SLOTS} user + {SYS_SLOTS} system slots)")
        return
    if current != updated:
        te.write_text(updated)
        print(f"gen_slots: wrote {te} "
              f"({USER_SLOTS} user + {SYS_SLOTS} system slots)")
    else:
        print(f"gen_slots: {te} already up to date")


if __name__ == "__main__":
    main()
