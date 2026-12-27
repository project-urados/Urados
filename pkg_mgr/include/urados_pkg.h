/*
 * urados_pkg.h - shared definitions for the Urados package tools.
 *
 *   urpkg  - package manager: install / start / verify. Runs as root.
 *   urdev  - developer tool: init / check / keygen / pack.
 *
 * Confinement is UNIX-only: a distinct UID and primary GID per app, private
 * UID-owned data, root-group runtime code permissions, and no_new_privs.
 *
 * Package format: a zip archive containing
 *   manifest.xml             XML manifest (schema in src/manifest.c)
 *   SIGNER_CERTS.pem         required PEM leaf/intermediate X.509 chain
 *   app/<rel>                payload files, run from /run/app/<name>/<rel>
 *   META-INF/MANIFEST.MF     APK/JAR-style SHA-256 digest of every file above
 *   META-INF/CERT.SF         SHA-256 digest of MANIFEST.MF and of each of its sections
 *   META-INF/CERT.SIG        publisher signature over the exact bytes of CERT.SF
 *
 * Verification order: CERT.SIG over CERT.SF (signer chain to an installed CA
 * root), then CERT.SF over MANIFEST.MF and each MANIFEST.MF section, then each
 * file's content against its MANIFEST.MF digest. Only SHA-256 is used. See
 * src/meta_files.c for the exact text format. Any added, removed or changed
 * file invalidates the package.
 *
 * Installed layout (every device path is prefixed by --root when one is given):
 *   /data/                                  root-owned, not g/o-writable; created 0711
 *   /data/app_progs/                        root:root 0700   root only
 *   /data/app_progs/.locks/                 root:root 0700   install/start serialization
 *   /data/app_progs/.staging/               root:root 0700   install staging
 *   /data/app_progs/<name>.zip              root:root 0600   trusted package
 *   /data/app/                              root:root 0711   traverse only
 *   /data/app/<name>/                       root:<name> 0710, parent protected
 *   /data/app/<name>/data/                  app UID:root 0700, private data
 *   /run/app/                               root:root 0711, runtime parent
 *   /run/app/<name>/                        root:<app> 0550 (user) or root:root 0550 (system)
 *
 * Every app has a dedicated primary group with the same name as the app user.
 * User-app processes additionally receive GID 1000; system-app processes
 * additionally receive GID 0. Runtime entries are root-owned and read/execute
 * only, so apps cannot alter their verified code. Data homes have no group or
 * other permissions.
 */
#ifndef URADOS_PKG_H
#define URADOS_PKG_H

#include <openssl/evp.h>
#include <stddef.h>
#include <sys/types.h>

#define PKG_NAME_MAX    32    /* app name: user name and ext4 folder/file name */
#define PKG_VERSION_MAX 63
#define PKG_LABEL_MAX   127
#define PKG_DESC_MAX    511
#define PKG_AUTHOR_MAX  127
#define PKG_ENTRY_MAX   255
#define PKG_PATH_MAX    1024
#define PKG_META_MAX    (1024u * 1024u)        /* manifest.xml, CERT.SIG, signer chain */
#define PKG_MF_MAX      (4u * 1024u * 1024u)   /* MANIFEST.MF and CERT.SF */
#define PKG_FILE_MAX    (256u * 1024u * 1024u) /* any single payload file */
#define PKG_ARCHIVE_MAX (1024u * 1024u * 1024u)
#ifndef PKG_UNPACKED_MAX
#define PKG_UNPACKED_MAX (1024ull * 1024ull * 1024ull)
#endif
#define PKG_FILES_MAX   4096
#define PKG_GROUPS_MAX  64
#define PKG_ARGS_MAX    64

#define PKG_MANIFEST_FILE  "manifest.xml"
#define PKG_SIGNER_CERTS_FILE "SIGNER_CERTS.pem"
#define PKG_MF_FILE        "META-INF/MANIFEST.MF"
#define PKG_SF_FILE        "META-INF/CERT.SF"
#define PKG_SIG_FILE       "META-INF/CERT.SIG"
#define PKG_CREATED_BY     "1.0 (Urados)"        /* Created-By header value */
#define PKG_ARCHIVE_SUFFIX ".zip"             /* trusted archive: <app-name>.zip */
#define PKG_SYSTEM_ARCHIVE_SUFFIX ".system.zip" /* trusted system app: <app-name>.system.zip */
#define PKG_SYSTEM_KEYS_SUBDIR "/etc/urados/system-keys" /* CA roots allowed to sign system apps */
#define PKG_SYSTEM_ENV     "URADOS_SYSTEM_APP" /* set in a system app's environment; marks its processes */
#define PKG_SYSTEM_PATH    "/urados/bin/system:/urados/bin/user:/usr/local/sbin:" \
                           "/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
#define PKG_KEYS_SUBDIR    "/etc/urados/keys" /* administrator-installed X.509 CA roots */
#define PKG_PYTHON_DEFAULT "/urados/bin/python3" /* device Python 3 that runs .pyz entries */
#define PKG_PYZ_SUFFIX     ".pyz"            /* PyApp zipapp entry; run by the device Python */
#define PKG_DATA_DIR       "/data"
#define PKG_PROGS_DIR      "/data/app_progs"
#define PKG_STAGING_DIR    ".staging"
#define PKG_APPDATA_DIR    "/data/app"
#define PKG_APP_DATA_SUBDIR "data"
#define PKG_RUN_DIR        "/run/app"
#define PKG_USER_UTILS     "/urados/bin/user"
#define PKG_ZIP_APP_PREFIX "app/"             /* payload prefix inside the zip */
#define PKG_ENTRY_PREFIX   "apps/"            /* canonical manifest <entry> prefix */
#define PKG_LEGACY_ENTRY_PREFIX "system_cache/app/" /* accepted for old packages */

typedef struct {
    char name[PKG_NAME_MAX + 1];
    char version[PKG_VERSION_MAX + 1];
    char label[PKG_LABEL_MAX + 1];
    char description[PKG_DESC_MAX + 1];
    char author[PKG_AUTHOR_MAX + 1];
    char entry[PKG_ENTRY_MAX + 1];   /* e.g. apps/bin/notes */
    int system;                      /* <system>true</system>: system trust/PATH class, see PACKAGE-MANAGER.md */
} pkg_manifest;

typedef struct {
    const char *country;
    const char *state;
    const char *locality;
    const char *organization;
    const char *organizational_unit;
    const char *common_name;
    const char *email;
} pkg_cert_subject;

typedef struct {
    char *name;          /* zip entry name, owned by pkg_verified */
    char hex[65];        /* sha256 of the file contents */
} pkg_digest;

/* Result of a successful verification. Release with pkg_verified_free(). */
typedef struct {
    pkg_manifest manifest;
    pkg_digest *digests; /* sorted; includes manifest.xml and signer chain, excludes META-INF/ */
    size_t ndigests;
    char signer[65];     /* SHA-256 of the DER leaf signer certificate */
} pkg_verified;

/* Options shared by the urpkg commands. */
typedef struct {
    const char *root;            /* "" for the device, or an absolute staging prefix */
    const char *keys_dir;        /* PEM-encoded trusted X.509 CA certificates (user apps) */
    const char *system_keys_dir; /* CA roots that may sign system apps; never used for user apps */
    const char *python;          /* device Python 3 interpreter for .pyz entries (absolute) */
} pkg_opts;

/* Options for the commands that stop a running app (stop, update, uninstall). */
typedef struct {
    int force;             /* send SIGKILL at once instead of SIGTERM first */
    int timeout_ms;        /* grace period after SIGTERM before SIGKILL */
} pkg_stop_opts;

/* common.c */
void pkg_seterr(char *err, size_t errlen, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
int  pkg_name_valid(const char *name);
int  pkg_version_valid(const char *v);
int  pkg_path_safe(const char *p);
int  pkg_version_compare(const char *a, const char *b);
int  pkg_entry_zipname(const char *entry, char *out, size_t outlen);
int  pkg_entry_suffix(const char *entry, char *out, size_t outlen);
int  pkg_entry_is_pyz(const char *entry);
int  pkg_digest_cmp(const void *a, const void *b);
void pkg_hex_encode(const unsigned char *md, size_t len, char hex[65]);
void pkg_sha256(const void *data, size_t len, char hex[65]);
int  pkg_read_file(const char *path, size_t max, unsigned char **out, size_t *outlen);
int  pkg_write_all(int fd, const void *buf, size_t len);
char *pkg_join(const char *root, const char *path);

/* crypto.c */
int  pkg_check_signature(EVP_PKEY **keys, size_t n, const unsigned char *data,
                         size_t dlen, const unsigned char *sig, size_t slen);
int  pkg_sign_data(EVP_PKEY *key, const unsigned char *data, size_t dlen,
                   unsigned char **sig, size_t *slen);
int  pkg_load_private_key(const char *path, EVP_PKEY **key, char *err, size_t errlen);
int  pkg_generate_key(const char *priv_path, const char *pub_path, int encrypt,
                      char *err, size_t errlen);
int  pkg_validate_signer_certificate(const unsigned char *chain, size_t chainlen,
                                     EVP_PKEY *key, char *err, size_t errlen);
int  pkg_verify_certificate_signature(const unsigned char *chain, size_t chainlen,
                                      const char *roots_dir,
                                      const unsigned char *data, size_t datalen,
                                      const unsigned char *sig, size_t siglen,
                                      char *err, size_t errlen);
int  pkg_create_csr(const char *keypath, const char *csrpath,
                    const pkg_cert_subject *subject, char *err, size_t errlen);
int  pkg_signer_fingerprint(const unsigned char *chain, size_t chainlen, char hex[65],
                            char *err, size_t errlen);

/* meta_files.c (APK/JAR-style MANIFEST.MF and CERT.SF, SHA-256 only) */
int  pkg_meta_build(const pkg_digest *d, size_t n, unsigned char **mf, size_t *mflen,
                    unsigned char **sf, size_t *sflen, char *err, size_t errlen);
int  pkg_meta_verify(const unsigned char *mf, size_t mflen, const unsigned char *sf,
                     size_t sflen, const pkg_digest *d, size_t n, char *err, size_t errlen);

/* archive.c */
int  pkg_verify(const char *zip_path, const char *keys_dir, pkg_verified *v,
                char *err, size_t errlen);
int  pkg_extract(const char *zip_path, int appfd, uid_t uid, gid_t gid, mode_t mode,
                 const pkg_verified *v, char *err, size_t errlen);
void pkg_verified_free(pkg_verified *v);

/* manifest.c */
int  pkg_manifest_parse(const unsigned char *buf, size_t len, pkg_manifest *m,
                        char *err, size_t errlen);

/* sys.c */
int  pkg_run(char *const argv[]);
int  pkg_rm_entry_at(int dirfd, const char *name, int depth);
int  pkg_open_subdir(int dirfd, const char *name, mode_t mode, uid_t uid, gid_t gid);
int  pkg_lookup_passwd(const char *root, const char *name, uid_t *uid, gid_t *gid);
int  pkg_lookup_group(const char *root, const char *name, gid_t *gid);

/* fetch.c */
int  pkg_fetch(const char *src, int fd, size_t max, char *err, size_t errlen);

/* pack.c (urdev) */
int  pkg_init_project(const char *dir, const char *name, const char *version,
                      char *err, size_t errlen);
int  pkg_check_project(const char *dir, pkg_manifest *m, char *err, size_t errlen);
int  pkg_pack(const char *dir, const char *out_zip, EVP_PKEY *key,
              const char *cert_chain_path,
              char *err, size_t errlen);

/* install.c (urpkg) */
int  pkg_cmd_install(const char *source, int system, const pkg_opts *o);
int  pkg_cmd_start(const char *name, int argc, char **argv, const pkg_opts *o);
int  pkg_cmd_verify(const char *zip, int system, const pkg_opts *o);
int  pkg_cmd_update(const char *source, const pkg_stop_opts *so, int system, const pkg_opts *o);
int  pkg_cmd_stop(const char *name, const pkg_stop_opts *so, const pkg_opts *o);
int  pkg_cmd_uninstall(const char *name, const pkg_stop_opts *so, const pkg_opts *o);

#endif
