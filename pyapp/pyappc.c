/*
 * pyappc - production Python application compiler for Urados.
 *
 * The compiler itself is C.  A small, deterministic Python helper is invoked
 * through the selected Python runtime to assemble source files into executable
 * zipapps containing compressed .py files.  No .pyc bytecode is generated, so
 * the archive is independent of the device Python's magic number and version.
 * The package payload contains lib/ and the generated .pyz files; no shell
 * launcher is generated.
 *
 * Build configuration (default: <source-dir>/Appconfig; pyapp.conf is a
 * compatibility fallback):
 *
 *   # The first .pyz is the package entry point.
 *   include=config/common.appconfig
 *   TestFile.pyz=src/test/<files>
 *   Helpers.pyz=src/helpers/<files>
 *   native-lib=libhelper.so:native/helper.c,native/other.c
 *   native-include=include
 *   native-cflags=-std=c11 -O2
 *   native-ldflags=-lm
 *
 * A selected directory/glob must contain __main__.py or main.py.  The latter
 * is stored as __main__.py.  Other .py files retain their relative names.
 * Includes are processed depth-first in declaration order and relative to the
 * Appconfig that contains them.
 */
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PATH_MAX_SAFE 4096

static char copy_src[PATH_MAX_SAFE], copy_dst[PATH_MAX_SAFE];
static int copy_rc;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "pyappc: error: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static int runv(char *const argv[])
{
    pid_t pid = fork();
    int st;
    if (pid < 0) return -1;
    if (pid == 0) { execv(argv[0], argv); _exit(127); }
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static void mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX_SAFE], *p;
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) die("path too long");
    for (p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) die("cannot create %s: %s", tmp, strerror(errno));
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) die("cannot create %s: %s", tmp, strerror(errno));
}

static void join(char *out, size_t n, const char *a, const char *b)
{
    if (snprintf(out, n, "%s/%s", a, b) >= (int)n) die("path too long");
}

static int valid_name(const char *s)
{
    size_t i, n = strlen(s);
    if (n == 0 || n > 32 || !((s[0] >= 'a' && s[0] <= 'z') || s[0] == '_')) return 0;
    for (i = 1; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_' || s[i] == '-')) return 0;
    return 1;
}

static int valid_version(const char *s)
{
    size_t i, n = strlen(s);
    if (n == 0 || n > 63) return 0;
    for (i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
              (s[i] >= '0' && s[i] <= '9') || strchr(".+~:-_", s[i]))) return 0;
    return 1;
}

static int copy_tree_cb(const char *fpath, const struct stat *sb, int type, struct FTW *ftwbuf)
{
    const char *rel = fpath + strlen(copy_src);
    char dst[PATH_MAX_SAFE];
    (void)sb; (void)ftwbuf;
    if (*rel == '/') rel++;
    if (!*rel) return 0;
    if (snprintf(dst, sizeof(dst), "%s/%s", copy_dst, rel) >= (int)sizeof(dst)) { copy_rc = -1; return 1; }
    if (type == FTW_D) {
        if (mkdir(dst, 0755) != 0 && errno != EEXIST) { copy_rc = -1; return 1; }
    } else if (type == FTW_F) {
        int in = open(fpath, O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        char buf[65536]; ssize_t nr;
        if (in < 0 || out < 0) { if (in >= 0) close(in); if (out >= 0) close(out); copy_rc = -1; return 1; }
        while ((nr = read(in, buf, sizeof(buf))) > 0) {
            ssize_t off = 0;
            while (off < nr) { ssize_t nw = write(out, buf + off, (size_t)(nr - off)); if (nw <= 0) { copy_rc = -1; break; } off += nw; }
            if (copy_rc) break;
        }
        if (nr < 0) copy_rc = -1;
        close(in); close(out);
        if (copy_rc) return 1;
    } else if (type == FTW_SL) {
        fprintf(stderr, "pyappc: refusing symlink %s\n", fpath);
        copy_rc = -1; return 1;
    } else { copy_rc = -1; return 1; }
    return 0;
}

static void copy_tree(const char *src, const char *dst)
{
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISDIR(st.st_mode)) die("source directory %s is missing", src);
    mkdir_p(dst, 0755);
    snprintf(copy_src, sizeof(copy_src), "%s", src);
    snprintf(copy_dst, sizeof(copy_dst), "%s", dst);
    copy_rc = 0;
    if (nftw(src, copy_tree_cb, 32, FTW_PHYS) != 0 || copy_rc) die("cannot copy %s", src);
}

static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) die("cannot write %s: %s", path, strerror(errno));
    if (fputs(text, f) == EOF || fclose(f) != 0) die("cannot write %s", path);
}

static void write_manifest(const char *path, const char *name, const char *version,
                           const char *entry, int system)
{
    FILE *f = fopen(path, "w");
    if (!f) die("cannot write %s: %s", path, strerror(errno));
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package>\n"
               "  <name>%s</name>\n  <version>%s</version>\n"
               "  <entry>apps/%s</entry>\n"
               "  <label>%s</label>\n  <description>Python application</description>\n"
               "  <author>PyApp</author>\n%s</package>\n",
            name, version, entry, name, system ? "  <system>true</system>\n" : "");
    if (fclose(f) != 0) die("cannot write manifest");
}

static const char *builder_script =
"import glob, os, re, shlex, subprocess, sys, tempfile, zipfile\n"
"src, conf, outdir, runtime, entryfile = sys.argv[1:6]\n"
"rules=[]\n"
"native_rules=[]\n"
"native_includes=[]\n"
"native_cflags=[]\n"
"native_ldflags=[]\n"
"def load_config(path, stack=()):\n"
"  path=os.path.realpath(path)\n"
"  if path in stack: raise SystemExit('Appconfig include cycle: '+' -> '.join(stack+(path,)))\n"
"  try: f=open(path, encoding='utf-8')\n"
"  except OSError as e: raise SystemExit(f'cannot open Appconfig {path}: {e}')\n"
"  with f:\n"
"    for lineno, raw in enumerate(f, 1):\n"
"      line=raw.split('#',1)[0].strip()\n"
"      if not line: continue\n"
"      if '=' not in line: raise SystemExit(f'{path}:{lineno}: expected include=FILE or NAME.pyz=GLOB')\n"
"      key, value=line.split('=',1); key=key.strip(); value=value.strip()\n"
"      if key == 'include':\n"
"        if not value: raise SystemExit(f'{path}:{lineno}: empty include path')\n"
"        child=value if os.path.isabs(value) else os.path.join(os.path.dirname(path),value)\n"
"        load_config(child, stack+(path,)); continue\n"
"      if key == 'native-lib':\n"
"        if ':' not in value: raise SystemExit(f'{path}:{lineno}: expected native-lib=libNAME.so:source.c[,source.c...]')\n"
"        output, raw_sources=value.split(':',1)\n"
"        if not re.fullmatch(r'[A-Za-z0-9_.+-]+\\.so', output) or output == '.so':\n"
"          raise SystemExit(f'{path}:{lineno}: native library output must be a simple .so filename')\n"
"        sources=[part.strip() for part in raw_sources.split(',') if part.strip()]\n"
"        if not sources or any(not item.endswith('.c') for item in sources):\n"
"          raise SystemExit(f'{path}:{lineno}: native-lib requires one or more .c source paths')\n"
"        base=os.path.dirname(path)\n"
"        source_paths=[os.path.realpath(os.path.join(base,item)) for item in sources]\n"
"        missing=[item for item in source_paths if not os.path.isfile(item)]\n"
"        if missing: raise SystemExit(f'{path}:{lineno}: native source not found: {missing[0]}')\n"
"        native_rules.append((output,source_paths,base)); continue\n"
"      if key == 'native-include':\n"
"        if not value: raise SystemExit(f'{path}:{lineno}: empty native-include path')\n"
"        include=value if os.path.isabs(value) else os.path.join(os.path.dirname(path),value)\n"
"        if not os.path.isdir(include): raise SystemExit(f'{path}:{lineno}: native include directory not found: {include}')\n"
"        native_includes.append(os.path.realpath(include)); continue\n"
"      if key in ('native-cflags','native-ldflags'):\n"
"        try: flags=shlex.split(value)\n"
"        except ValueError as e: raise SystemExit(f'{path}:{lineno}: invalid native flags: {e}')\n"
"        (native_cflags if key == 'native-cflags' else native_ldflags).extend(flags); continue\n"
"      name, pattern=key, value\n"
"      if not name.endswith('.pyz') or '/' in name or name in ('.pyz','..pyz'):\n"
"        raise SystemExit(f'{path}:{lineno}: output must be a simple .pyz filename')\n"
"      if not pattern: raise SystemExit(f'{path}:{lineno}: empty source pattern')\n"
"      rules.append((name, pattern))\n"
"load_config(conf)\n"
"if not rules: raise SystemExit(f'{conf}: no .pyz rules')\n"
"if native_rules:\n"
"  compiler=shlex.split(os.environ.get('CC','cc'))\n"
"  if not compiler: raise SystemExit('CC is empty; set CC to a C compiler')\n"
"  libdir=os.path.join(outdir,'lib'); os.makedirs(libdir,exist_ok=True)\n"
"  for output, sources, config_dir in native_rules:\n"
"    target=os.path.join(libdir,output)\n"
"    includes=[config_dir,os.path.join(config_dir,'include')]+native_includes\n"
"    command=compiler+['-shared','-fPIC','-O2']\n"
"    for directory in dict.fromkeys(includes):\n"
"      if os.path.isdir(directory): command.extend(['-I',directory])\n"
"    command+=native_cflags+sources+native_ldflags+['-o',target]\n"
"    print('pyappc: compiling '+output,file=sys.stderr)\n"
"    try: result=subprocess.run(command,check=False)\n"
"    except OSError as e: raise SystemExit(f'cannot run C compiler {compiler[0]}: {e}')\n"
"    if result.returncode: raise SystemExit(f'native library build failed for {output} ({result.returncode})')\n"
"for name, pattern in rules:\n"
"  full=os.path.join(src, pattern)\n"
"  matches=sorted(glob.glob(full, recursive=True))\n"
"  if os.path.isdir(full): matches=sorted(glob.glob(os.path.join(full,'*.py')))\n"
"  files=[p for p in matches if os.path.isfile(p) and p.endswith('.py')]\n"
"  if not files: raise SystemExit(f'{name}: pattern selected no .py files: {pattern}')\n"
"  chosen=None\n"
"  for p in files:\n"
"    if os.path.basename(p) == '__main__.py': chosen=p; break\n"
"  if chosen is None:\n"
"    for p in files:\n"
"      if os.path.basename(p) == 'main.py': chosen=p; break\n"
"  if chosen is None: raise SystemExit(f'{name}: source pattern must contain __main__.py or main.py')\n"
"  entries={}\n"
"  base=os.path.commonpath(files)\n"
"  if not os.path.isdir(base): base=os.path.dirname(base)\n"
"  for p in files:\n"
"    rel=os.path.relpath(p, base).replace(os.sep,'/')\n"
"    arc='__app_main__.py' if p == chosen else rel\n"
"    if arc in entries: raise SystemExit(f'{name}: duplicate archive entry {arc}')\n"
"    entries[arc]=p\n"
"  bootstrap=os.path.join(outdir,'.pyappc-main.py')\n"
"  with open(bootstrap,'w',encoding='utf-8') as f:\n"
"    f.write(\"import os,runpy,sys\\n\"\n"
"            \"_p=os.path.dirname(sys.path[0])\\n\"\n"
"            \"sys.path.insert(0,os.path.join(_p,'lib'))\\n\"\n"
"            \"runpy.run_module('__app_main__',run_name='__main__')\\n\")\n"
"  dst=os.path.join(outdir,name)\n"
"  fd,tmp=tempfile.mkstemp(suffix='.pyz', dir=outdir); os.close(fd)\n"
"  try:\n"
"    with zipfile.ZipFile(tmp,'w',compression=zipfile.ZIP_DEFLATED,compresslevel=9) as z:\n"
"      for arc in sorted(entries): z.write(entries[arc],arc)\n"
"      z.write(bootstrap,'__main__.py')\n"
"    with open(tmp,'rb') as f: data=f.read()\n"
"    with open(dst,'wb') as f: f.write(('#!'+runtime+'\\n').encode()); f.write(data)\n"
"    os.chmod(dst,0o755); os.unlink(tmp); os.unlink(bootstrap)\n"
"  except Exception:\n"
"    try: os.unlink(tmp)\n"
"    except OSError: pass\n"
"    try: os.unlink(bootstrap)\n"
"    except OSError: pass\n"
"    raise\n"
"with open(entryfile,'w',encoding='utf-8') as f: f.write(rules[0][0]+'\\n')\n";

static void usage(void)
{
    puts("usage: pyappc build <source-dir> <output.zip> --name NAME --version VERSION --key KEY --cert CHAIN [--config FILE] [--python PATH] [--runtime-python PATH] [--urdev PATH] [--system]");
}

int main(int argc, char **argv)
{
    const char *src, *out, *name = NULL, *version = NULL, *key = NULL, *cert = NULL;
    const char *config = NULL, *python = NULL, *runtime_python = "/urados/bin/python3";
    const char *urdev = "urdev";
    int system_flag = 0, i, rc;
    char tmp[] = "/tmp/pyappc.XXXXXX", path[PATH_MAX_SAFE], app[PATH_MAX_SAFE],
         conf_abs[PATH_MAX_SAFE], entry_file[PATH_MAX_SAFE], *td, first_entry[256];
    char *pack_argv[10];
    if (argc < 4 || strcmp(argv[1], "build") != 0) { usage(); return 2; }
    src = argv[2]; out = argv[3];
    for (i = 4; i < argc; i++) {
        if (i + 1 < argc && strcmp(argv[i], "--name") == 0) name = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--version") == 0) version = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--key") == 0) key = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--cert") == 0) cert = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--config") == 0) config = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--python") == 0) python = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--runtime-python") == 0) runtime_python = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--urdev") == 0) urdev = argv[++i];
        else if (strcmp(argv[i], "--system") == 0) system_flag = 1;
        else { usage(); return 2; }
    }
    if (!name || !version || !key || !cert) { usage(); return 2; }
    if (!valid_name(name)) die("invalid --name (use [a-z_][a-z0-9_-]*, max 32 bytes)");
    if (!valid_version(version)) die("invalid --version (use package-safe characters, max 63 bytes)");
    if (runtime_python[0] != '/') die("--runtime-python must be an absolute path");
    if (!config) {
        join(conf_abs, sizeof(conf_abs), src, "Appconfig");
        if (access(conf_abs, R_OK) != 0)
            join(conf_abs, sizeof(conf_abs), src, "pyapp.conf");
        config = conf_abs;
    }
    if (!python) {
        const char *env = getenv("PYAPP_PYTHON");
        if (env && *env) python = env;
        else if (access("/urados/bin/python3", X_OK) == 0) python = "/urados/bin/python3";
        else if (access("/bin/python3", X_OK) == 0) python = "/bin/python3";
        else python = "python3";
    }
    td = mkdtemp(tmp); if (!td) die("cannot create temporary directory: %s", strerror(errno));
    join(app, sizeof(app), td, "app"); mkdir_p(app, 0755);
    join(path, sizeof(path), src, "lib");
    if (access(path, F_OK) == 0) { char d[PATH_MAX_SAFE]; join(d, sizeof(d), app, "lib"); copy_tree(path, d); }
    join(path, sizeof(path), src, "resources");
    if (access(path, F_OK) == 0) { char d[PATH_MAX_SAFE]; join(d, sizeof(d), app, "resources"); copy_tree(path, d); }
    join(path, sizeof(path), td, "compile.py"); write_text(path, builder_script);
    join(entry_file, sizeof(entry_file), td, "entry.txt");
    {
        char *pyargv[] = { (char *)python, path, (char *)src, (char *)config, app,
                           (char *)runtime_python, entry_file, NULL };
        rc = runv(pyargv);
    }
    if (rc != 0) die("Python compiler failed (%d)", rc);
    /* Read the first rule after recursive includes have been resolved. */
    {
        FILE *f = fopen(entry_file, "r");
        if (!f) die("compiler did not produce its entry record");
        first_entry[0] = '\0';
        if (!fgets(first_entry, sizeof(first_entry), f)) die("compiler produced an empty entry record");
        fclose(f);
        first_entry[strcspn(first_entry, "\r\n")] = '\0';
        if (!first_entry[0]) die("configuration has no first .pyz rule");
    }
    join(path, sizeof(path), td, "manifest.xml"); write_manifest(path, name, version, first_entry, system_flag);
    pack_argv[0] = (char *)urdev; pack_argv[1] = "pack"; pack_argv[2] = td; pack_argv[3] = (char *)out;
    pack_argv[4] = "--key"; pack_argv[5] = (char *)key; pack_argv[6] = "--cert"; pack_argv[7] = (char *)cert; pack_argv[8] = NULL;
    rc = runv(pack_argv); if (rc != 0) die("urdev pack failed (%d)", rc);
    printf("built PyApp package %s\n", out);
    { char rm[PATH_MAX_SAFE + 16]; int cleanup_rc;
      snprintf(rm, sizeof(rm), "rm -rf -- '%s'", td);
      cleanup_rc = system(rm); (void)cleanup_rc;
    }
    return 0;
}
