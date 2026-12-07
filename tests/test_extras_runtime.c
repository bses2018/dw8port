/* dw8port extras: achievements and save backups of the runtime, without the game (extras agent).
 * Runs in a scratch folder: ./user/savedata is backed up, and the trophies are read from the game
 * folder given as the first argument (sce_sys/trophy/trophy00.trp).
 *
 *   clang -std=c11 -Wall -Wextra -Isrc -I. -pthread -o test_extras_runtime.exe \
 *       tests/test_extras_runtime.c src/runtime_achievements.c src/runtime_savebackup.c
 *   cd <scratch>; cp -r <work>/user/savedata user/
 *   DW8_SAVE_BACKUPS=2 test_extras_runtime.exe <CUSA00365> backup     a backup (again: "unchanged")
 *   test_extras_runtime.exe <CUSA00365> unlock 14 15                 user/achievements.json
 *   test_extras_runtime.exe <CUSA00365> unlock $(seq 1 43)           the platinum (0) follows */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *game = ".";
static FILE *files[16];
const char *runtime_file_user_dir(void) { return "user"; }
int64_t runtime_file_open(const char *p, int f, int m) {
    (void)f; (void)m;
    char path[1024];
    snprintf(path, sizeof path, "%s%s", game, strncmp(p, "/app0", 5) ? p : p + 5);
    for (int i = 3; i < 16; ++i)
        if (!files[i]) { files[i] = fopen(path, "rb"); return files[i] ? i : -1; }
    return -1;
}
int64_t runtime_file_close(int fd) { fclose(files[fd]); files[fd] = NULL; return 0; }
int64_t runtime_file_read(int fd, void *b, uint64_t n) { return (int64_t)fread(b, 1, n, files[fd]); }
int64_t runtime_file_pread(int fd, void *b, uint64_t n, int64_t o) {
    fseek(files[fd], (long)o, SEEK_SET);
    return (int64_t)fread(b, 1, n, files[fd]);
}
void ucgpu_achievement_notice(const char *name, const char *detail, int grade, const void *png, uint64_t size) {
    printf("notice: %s | %s | %c | picture %llu bytes%s\n", name, detail, grade ? grade : '?',
           (unsigned long long)size, png && !memcmp(png, "\x89PNG", 4) ? " (PNG)" : "");
}
void runtime_save_backup_at_start(void);
void runtime_achievements_register(void);
void runtime_achievements_unlock(int32_t id);

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <game folder> backup | unlock <id>...\n", argv[0]); return 2; }
    game = argv[1];
    if (!strcmp(argv[2], "backup")) { runtime_save_backup_at_start(); return 0; }
    runtime_achievements_register();
    for (int i = 3; i < argc; ++i) runtime_achievements_unlock(atoi(argv[i]));
    return 0;
}
