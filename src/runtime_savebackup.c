/* dw8port: automatic save backups at launch (work/agents/extras.md). Off by default.
 *
 * With save_backups=N in dw8port.ini (UC_CONFIG; menu GAME > Save backups) or DW8_SAVE_BACKUPS=N,
 * each launch copies <user>/savedata to <user>/savedata_backups/<YYYYMMDD-HHMMSS>/ before the game
 * reads it, unless nothing changed since the newest backup (same files, sizes and times: manifest.txt
 * in each backup), then keeps the newest N (older ones of that name pattern are deleted; other folders
 * there, such as the restore tool's "-before-restore" copies, are left alone). A backup is made in
 * "<name>.tmp" and renamed when complete. Restore: tools/dw8_save_backup.py. */
#include "runtime.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#define BACKUP_PATH 1024

static int backup_count_setting(void) {
    const char *env=getenv("DW8_SAVE_BACKUPS");
    if (env && *env) return atoi(env);
    const char *config=getenv("UC_CONFIG");
    FILE *f=config && *config ? fopen(config,"r") : NULL;
    int count=0;
    char line[256];
    while (f && fgets(line,sizeof(line),f))
        if (!strncmp(line,"save_backups=",13)) count=atoi(line+13);
    if (f) fclose(f);
    return count<0 ? 0 : count>50 ? 50 : count;
}

typedef struct { char *data; size_t size, cap; } Text;
static void text_add(Text *t, const char *s) {
    const size_t n=strlen(s);
    if (t->size+n+1>t->cap) {
        const size_t cap=(t->size+n+1)*2;
        char *grown=realloc(t->data,cap);
        if (!grown) return;
        t->data=grown; t->cap=cap;
    }
    memcpy(t->data+t->size,s,n+1);
    t->size+=n;
}

/* Every file under root (names sorted per folder): "path size mtime" lines. */
static void manifest(const char *root, const char *rel, Text *out) {
    char path[BACKUP_PATH];
    snprintf(path,sizeof(path),"%s%s%s",root,*rel ? "/" : "",rel);
    DIR *dir=opendir(path);
    if (!dir) return;
    char *names[512]; int n=0;
    for (struct dirent *e; (e=readdir(dir)) && n<512; )
        if (strcmp(e->d_name,".") && strcmp(e->d_name,"..")) names[n++]=strdup(e->d_name);
    closedir(dir);
    for (int i=1;i<n;++i) for (int j=i;j>0 && strcmp(names[j-1],names[j])>0;--j) { char *t=names[j]; names[j]=names[j-1]; names[j-1]=t; }
    for (int i=0;i<n;++i) {
        char sub[BACKUP_PATH], full[BACKUP_PATH];
        snprintf(sub,sizeof(sub),"%s%s%s",rel,*rel ? "/" : "",names[i]);
        snprintf(full,sizeof(full),"%s/%s",root,sub);
        struct stat st;
        if (!stat(full,&st)) {
            if (S_ISDIR(st.st_mode)) manifest(root,sub,out);
            else {
                char line[BACKUP_PATH+64];
                snprintf(line,sizeof(line),"%s %lld %lld\n",sub,(long long)st.st_size,(long long)st.st_mtime);
                text_add(out,line);
            }
        }
        free(names[i]);
    }
}

static int copy_tree(const char *from, const char *to, uint64_t *bytes) {
    if (mkdir(to,0755) && errno!=EEXIST) return -1;
    DIR *dir=opendir(from);
    if (!dir) return -1;
    int failed=0;
    for (struct dirent *e; (e=readdir(dir)); ) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char a[BACKUP_PATH], b[BACKUP_PATH];
        snprintf(a,sizeof(a),"%s/%s",from,e->d_name);
        snprintf(b,sizeof(b),"%s/%s",to,e->d_name);
        struct stat st;
        if (stat(a,&st)) { failed=1; continue; }
        if (S_ISDIR(st.st_mode)) { if (copy_tree(a,b,bytes)) failed=1; continue; }
        FILE *in=fopen(a,"rb"), *out=in ? fopen(b,"wb") : NULL;
        char chunk[65536];
        size_t got;
        while (in && out && (got=fread(chunk,1,sizeof(chunk),in))>0) {
            if (fwrite(chunk,1,got,out)!=got) { failed=1; break; }
            *bytes+=got;
        }
        if (!in || !out || ferror(in)) failed=1;
        if (in) fclose(in);
        if (out && fclose(out)) failed=1;
        /* The file's own time, so a restored backup matches its manifest. */
        struct utimbuf times={st.st_atime,st.st_mtime};
        if (!failed) utime(b,&times);
    }
    closedir(dir);
    return failed ? -1 : 0;
}

static void remove_tree(const char *path) {
    DIR *dir=opendir(path);
    if (dir) {
        for (struct dirent *e; (e=readdir(dir)); ) {
            if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
            char sub[BACKUP_PATH];
            snprintf(sub,sizeof(sub),"%s/%s",path,e->d_name);
            struct stat st;
            if (!stat(sub,&st) && S_ISDIR(st.st_mode)) remove_tree(sub);
            else remove(sub);
        }
        closedir(dir);
    }
    rmdir(path);
}

/* YYYYMMDD-HHMMSS, optionally followed by -N (two launches within a second). */
static int backup_name(const char *name) {
    if (strlen(name)<15) return 0;
    for (int i=0;i<15;++i) if (i==8 ? name[i]!='-' : !isdigit((unsigned char)name[i])) return 0;
    if (!name[15]) return 1;
    if (name[15]!='-' || !name[16]) return 0;
    for (const char *p=name+16;*p;++p) if (!isdigit((unsigned char)*p)) return 0;
    return 1;
}
static int newest_first(const void *a, const void *b) { return strcmp(*(char *const *)b,*(char *const *)a); }

/* The backups (backup_name folders) newest first; returns their count, names malloc'ed. */
static int list_backups(const char *root, char **names, int max) {
    DIR *dir=opendir(root);
    if (!dir) return 0;
    int n=0;
    for (struct dirent *e; (e=readdir(dir)) && n<max; ) if (backup_name(e->d_name)) names[n++]=strdup(e->d_name);
    closedir(dir);
    qsort(names,(size_t)n,sizeof(*names),newest_first);
    return n;
}

static char *read_file(const char *path) {
    FILE *f=fopen(path,"rb");
    if (!f) return NULL;
    char *data=NULL; size_t size=0, cap=0, got;
    char chunk[4096];
    while ((got=fread(chunk,1,sizeof(chunk),f))>0) {
        if (size+got+1>cap) { cap=(size+got+1)*2; char *grown=realloc(data,cap); if (!grown) { free(data); fclose(f); return NULL; } data=grown; }
        memcpy(data+size,chunk,got); size+=got;
    }
    fclose(f);
    if (!data) data=calloc(1,1); else data[size]=0;
    return data;
}

void runtime_save_backup_at_start(void) {
    const int keep=backup_count_setting();
    if (keep<=0) return;
    char source[BACKUP_PATH], root[BACKUP_PATH];
    snprintf(source,sizeof(source),"%s/savedata",runtime_file_user_dir());
    snprintf(root,sizeof(root),"%s/savedata_backups",runtime_file_user_dir());
    /* The current saves' manifest. */
    Text text={0};
    manifest(source,"",&text);
    char *current=text.data;
    const size_t current_size=text.size;
    if (!current_size) { printf("Save backups: no saves yet\n"); free(current); return; }
    mkdir(root,0755);
    char *names[256];
    int count=list_backups(root,names,255);
    int unchanged=0;
    if (count) {
        char path[BACKUP_PATH];
        snprintf(path,sizeof(path),"%s/%s/manifest.txt",root,names[0]);
        char *last=read_file(path);
        unchanged=last && !strcmp(last,current);
        free(last);
    }
    if (unchanged) {
        printf("Save backups: saves unchanged since backup %s (%d kept, up to %d)\n",names[0],count,keep);
    } else {
        char stamp[32], name[48], temp[BACKUP_PATH], final[BACKUP_PATH], data[BACKUP_PATH];
        const time_t now=time(NULL);
        struct tm tm;
#ifdef _WIN32
        localtime_s(&tm,&now);
#else
        localtime_r(&now,&tm);
#endif
        strftime(stamp,sizeof(stamp),"%Y%m%d-%H%M%S",&tm);
        snprintf(name,sizeof(name),"%s",stamp);
        for (int k=2;k<100;++k) {
            snprintf(final,sizeof(final),"%s/%s",root,name);
            struct stat st;
            if (stat(final,&st)) break;
            snprintf(name,sizeof(name),"%s-%d",stamp,k);
        }
        snprintf(temp,sizeof(temp),"%s/%s.tmp",root,name);
        snprintf(final,sizeof(final),"%s/%s",root,name);
        snprintf(data,sizeof(data),"%s/savedata",temp);
        remove_tree(temp);
        uint64_t bytes=0;
        int ok=mkdir(temp,0755)==0 && copy_tree(source,data,&bytes)==0;
        if (ok) {
            char path[BACKUP_PATH];
            snprintf(path,sizeof(path),"%s/manifest.txt",temp);
            FILE *f=fopen(path,"wb");
            ok=f && fwrite(current,1,current_size,f)==current_size;
            if (f && fclose(f)) ok=0;
        }
        if (ok && rename(temp,final)) ok=0;
        if (!ok) {
            printf("Save backups: copy to %s failed; the saves are untouched\n",temp);
            remove_tree(temp);
        } else {
            printf("Save backups: %s (%llu KB)\n",final,(unsigned long long)(bytes>>10));
            for (int i=count;i>0;--i) names[i]=names[i-1];
            names[0]=strdup(name);
            ++count;
        }
    }
    for (int i=0;i<count;++i) {
        if (i>=keep) {
            char old[BACKUP_PATH];
            snprintf(old,sizeof(old),"%s/%s",root,names[i]);
            remove_tree(old);
            printf("Save backups: removed old backup %s\n",names[i]);
        }
        free(names[i]);
    }
    free(current);
}
