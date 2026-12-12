/* Desktop test harness for the game importer (same C code as the Android app).
 *   import_test <game.pkg> <license> <dest_dir>
 * <license> is either a path to a 512-byte rif/work.bin, or a path to a text file holding the zRIF string
 * (the contents are never printed). Build: see import_test_build.sh */
/* With GR_IMPORT_USER_KEYS, pass a fourth argument: a local .grkeys bundle. */
#include "gr_import.h"
#include "gr_keys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
static int seek64(FILE *f, uint64_t o) { return _fseeki64(f, (long long)o, SEEK_SET); }
#else
static int seek64(FILE *f, uint64_t o) { return fseeko(f, (off_t)o, SEEK_SET); }
#endif

static int rd(void *ctx, uint64_t off, void *buf, size_t n) {
    FILE *f = (FILE *)ctx;
    if (seek64(f, off)) return -1;
    return fread(buf, 1, n, f) == n ? 0 : -1;
}
static int prog(void *ud, int phase, uint64_t done, uint64_t total, const char *item) {
    static int last_phase = -1, last_pct; static time_t t0;
    if (!t0) t0 = time(NULL);
    int pct = total ? (int)(done * 100 / total) : -1;
    if ((phase != last_phase || pct != last_pct) && (pct < 0 || pct % 5 == 0 || done == total)) {
        last_phase = phase;
        last_pct = pct;
        char progress[16] = "--";
        if (total) snprintf(progress, sizeof progress, "%d%%", pct);
        fprintf(stderr, "[%4lds] phase %d  %4s  %s\n", (long)(time(NULL) - t0), phase, progress, item ? item : "");
    }
    return 0;
}

int main(int argc, char **argv) {
#ifdef GR_IMPORT_USER_KEYS
    if (argc != 5) { fprintf(stderr, "usage: %s game.pkg license dest keys.grkeys\n", argv[0]); return 2; }
    FILE *kf = fopen(argv[4], "rb");
    if (!kf) { perror("key bundle"); return 2; }
    uint8_t bundle[GR_KEY_MAX + 1];
    size_t nkeys = fread(bundle, 1, sizeof bundle, kf);
    int key_error = ferror(kf);
    fclose(kf);
    GrKeyRows rows;
    GrImportKeys keys;
    if (key_error || !gr_key_bundle_parse(bundle, nkeys, &rows, &keys)) {
        fprintf(stderr, "Invalid Vita import key bundle.\n");
        return 2;
    }
#else
    if (argc < 4) { fprintf(stderr, "usage: %s game.pkg license dest\n", argv[0]); return 2; }
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("pkg"); return 2; }
    seek64(f, 0);
    fseek(f, 0, SEEK_END);
#ifdef _WIN32
    uint64_t size = (uint64_t)_ftelli64(f);
#else
    uint64_t size = (uint64_t)ftello(f);
#endif
    FILE *lf = fopen(argv[2], "rb");
    if (!lf) { perror("license"); return 2; }
    unsigned char lic[4096]; size_t ln = fread(lic, 1, sizeof lic - 1, lf); fclose(lf);
    GrImportParams p; memset(&p, 0, sizeof p);
#ifdef GR_IMPORT_USER_KEYS
    p.keys = &keys;
#else
    p.keys = gr_private_import_keys();
#endif
    p.src.read = rd; p.src.ctx = f; p.src.size = size;
    p.dest_root = argv[3];
    p.progress = prog;
    char zr[4200];
    if (ln == 512) { p.rif = lic; p.rif_len = ln; }
    else { memcpy(zr, lic, ln); zr[ln] = 0; p.zrif = zr; }
    char msg[512];
    int rc = gr_import_run(&p, msg, sizeof msg);
    fclose(f);
    fprintf(stderr, "result %d: %s\n", rc, msg);
    return rc;
}
