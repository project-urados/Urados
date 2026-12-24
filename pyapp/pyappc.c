/*
 * pyappc - build a Python application package without shipping Python source.
 *
 * The compiler itself is C. It stages lib/, py/, and resources/, invokes the
 * host's python3 only to compile module code objects into one bundle.pyc, and
 * delegates signing/package creation to urdev.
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
    if (pid == 0) { execvp(argv[0], argv); _exit(127); }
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
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') ||
              s[i] == '_' || s[i] == '-')) return 0;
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
    (void)ftwbuf;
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
    (void)sb;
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

static void write_manifest(const char *path, const char *name, const char *version, int system)
{
    FILE *f = fopen(path, "w");
    if (!f) die("cannot write %s: %s", path, strerror(errno));
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package>\n"
               "  <name>%s</name>\n  <version>%s</version>\n"
               "  <entry>system_cache/app/start.sh</entry>\n"
               "  <label>%s</label>\n  <description>Python application</description>\n"
               "  <author>PyApp</author>\n%s</package>\n",
            name, version, name, system ? "  <system>true</system>\n" : "");
    if (fclose(f) != 0) die("cannot write manifest");
}

static const char *builder_script =
"import marshal, os, py_compile, sys\n"
"src, out = sys.argv[1:3]\n"
"mods = {}\n"
"for root in ('py', 'lib'):\n"
"  base = os.path.join(src, root)\n"
"  if not os.path.isdir(base): continue\n"
"  for dp, dns, fns in os.walk(base):\n"
"    dns.sort(); fns.sort()\n"
"    for fn in fns:\n"
"      if not fn.endswith('.py'): continue\n"
"      path = os.path.join(dp, fn)\n"
"      rel = os.path.relpath(path, base)[:-3].replace(os.sep, '.')\n"
"      if rel.endswith('.__init__'): rel = rel[:-9]\n"
"      if not rel or rel in mods: raise SystemExit('duplicate Python module: '+rel)\n"
"      with open(path, encoding='utf-8') as f: text = f.read()\n"
"      code = compile(text, path, 'exec')\n"
"      mods[rel] = (marshal.dumps(code), rel == '' or os.path.basename(path) == '__init__.py')\n"
"if 'main' not in mods: raise SystemExit('py/ or lib/ must contain main.py')\n"
"parts = ['import importlib.abc, importlib.util, marshal, sys\\n', '_M = {}\\n']\n"
"for name in sorted(mods):\n"
"  blob, pkg = mods[name]\n"
"  parts.append('_M[%r] = (%r, %r)\\n' % (name, blob, pkg))\n"
"parts += [\"class F(importlib.abc.MetaPathFinder, importlib.abc.Loader):\\n\","
"          \"  def find_spec(self, fullname, path=None, target=None):\\n\","
"          \"    if fullname not in _M: return None\\n\","
"          \"    return importlib.util.spec_from_loader(fullname, self, is_package=_M[fullname][1])\\n\","
"          \"  def create_module(self, spec): return None\\n\","
"          \"  def exec_module(self, module):\\n\","
"          \"    code = marshal.loads(_M[module.__name__][0])\\n\","
"          \"    module.__file__ = '<pyapp:'+module.__name__+'>'\\n\","
"          \"    exec(code, module.__dict__)\\n\","
"          \"sys.meta_path.insert(0, F())\\n\","
"          \"if __name__ == '__main__':\\n\","
"          \"  import importlib\\n\","
"          \"  importlib.import_module('main').main()\\n\"]\n"
"source = ''.join(parts)\n"
"tmp = out + '.py'\n"
"with open(tmp, 'w', encoding='utf-8') as f: f.write(source)\n"
"py_compile.compile(tmp, cfile=out, doraise=True)\n"
"os.unlink(tmp)\n";

static void usage(void)
{
    puts("usage: pyappc build <source-dir> <output.zip> --name NAME --version VERSION --key KEY --cert CHAIN [--urdev PATH] [--system]");
}

int main(int argc, char **argv)
{
    const char *src, *out, *name = NULL, *version = NULL, *key = NULL, *cert = NULL;
    const char *urdev = "urdev"; int system_flag = 0, i, rc; char tmp[] = "/tmp/pyappc.XXXXXX";
    char path[PATH_MAX_SAFE], app[PATH_MAX_SAFE], script[PATH_MAX_SAFE], *td;
    char *pack_argv[10];
    if (argc < 4 || strcmp(argv[1], "build") != 0) { usage(); return 2; }
    src = argv[2]; out = argv[3];
    for (i = 4; i < argc; i++) {
        if (i + 1 < argc && strcmp(argv[i], "--name") == 0) name = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--version") == 0) version = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--key") == 0) key = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--cert") == 0) cert = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--urdev") == 0) urdev = argv[++i];
        else if (strcmp(argv[i], "--system") == 0) system_flag = 1;
        else { usage(); return 2; }
    }
    if (!name || !version || !key || !cert) { usage(); return 2; }
    if (!valid_name(name)) die("invalid --name (use [a-z_][a-z0-9_-]*, max 32 bytes)");
    if (!valid_version(version)) die("invalid --version (use package-safe characters, max 63 bytes)");
    td = mkdtemp(tmp); if (!td) die("cannot create temporary directory: %s", strerror(errno));
    join(app, sizeof(app), td, "app"); mkdir_p(app, 0755);
    join(path, sizeof(path), src, "resources"); if (access(path, F_OK) == 0) { char d[PATH_MAX_SAFE]; join(d, sizeof(d), app, "resources"); copy_tree(path, d); }
    join(path, sizeof(path), app, "pyapp"); mkdir_p(path, 0755);
    join(script, sizeof(script), path, "bundle.pyc");
    char builder[PATH_MAX_SAFE]; join(builder, sizeof(builder), td, "compile.py"); write_text(builder, builder_script);
    char *pyargv[] = { "python3", builder, (char *)src, script, NULL };
    rc = runv(pyargv); if (rc != 0) die("python3 compiler failed (%d)", rc);
    join(path, sizeof(path), app, "start.sh");
    { FILE *f = fopen(path, "w"); if (!f) die("cannot write start.sh"); fprintf(f, "#!/bin/sh\nexec /usr/bin/python3 /run/app/%s/pyapp/bundle.pyc \"$@\"\n", name); fclose(f); }
    join(path, sizeof(path), td, "manifest.xml"); write_manifest(path, name, version, system_flag);
    pack_argv[0] = (char *)urdev; pack_argv[1] = "pack"; pack_argv[2] = td; pack_argv[3] = (char *)out;
    pack_argv[4] = "--key"; pack_argv[5] = (char *)key; pack_argv[6] = "--cert"; pack_argv[7] = (char *)cert; pack_argv[8] = NULL;
    rc = runv(pack_argv); if (rc != 0) die("urdev pack failed (%d)", rc);
    printf("built PyApp %s\n", out);
    { char rm[PATH_MAX_SAFE + 16]; int cleanup_rc;
      snprintf(rm, sizeof(rm), "rm -rf -- '%s'", td);
      cleanup_rc = system(rm);
      (void)cleanup_rc;
    }
    return 0;
}
