/* dw8port: the game's PS4 trophies as the port's achievements (work/agents/extras.md).
 *
 * When the game unlocks a trophy (sceNpTrophyUnlockTrophy, runtime_services.c) it is recorded in
 * <user>/achievements.json, the list the launcher's Achievements page reads: one object per line,
 *   {"id": 12, "name": "...", "description": "...", "grade": "bronze", "hidden": false,
 *    "icon": "achievements/TROP012.png", "unlocked_at": "2026-11-06T12:34:56Z", "unlocked_unix": 1793...}
 * ("unlocked_at": null and "unlocked_unix": 0 while locked), written whole and moved in place.
 * Names, descriptions and grades come from <user>/achievements/trophies.tsv (tools/dw8_achievements.py:
 * from the game's trophy00.trp, decrypted with the player's own trophy key when there is one); without
 * it a trophy is "Trophy <id>". The pictures are read from /app0/sce_sys/trophy/trophy00.trp (the
 * tool also extracts them to <user>/achievements/ for the launcher). The platinum unlocks itself once
 * every other trophy is, as on a PS4. A notice is shown over the game when achievement_toasts=1
 * (ucgpu_achievement_notice). The game's own view of trophies is unchanged: the calls answer as
 * before (0, no platinum id).
 * Modelled on OCTR's trophies (github.com/Ryu7w7/OCTR-NitroFueled-PC, src/runtime_services.c,
 * GPL-2.0-or-later). */
#include "runtime.h"
#include "gpu/ucgpu.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define ACH_MAX 128
static pthread_mutex_t ach_lock=PTHREAD_MUTEX_INITIALIZER;
static int ach_loaded, ach_total, ach_platinum=-1;
static uint64_t ach_unlocked[ACH_MAX];   /* unix time, 0: locked */
static char ach_grade[ACH_MAX];          /* 'P' 'G' 'S' 'B', 0 unknown */
static char ach_hidden[ACH_MAX];
static char *ach_name[ACH_MAX], *ach_detail[ACH_MAX];

static void ach_path(char *out, size_t size, const char *file) {
    snprintf(out,size,"%s/%s",runtime_file_user_dir(),file);
}

/* trophy00.trp (big-endian; 64-byte entries at 0x60: 32-byte name, u64 offset, u64 size): the number
 * of TROPnnn.PNG pictures, or with id >= 0 that picture (malloc'ed) in *png. */
static int ach_trp(int id, unsigned char **png, uint64_t *png_size) {
    int fd=(int)runtime_file_open("/app0/sce_sys/trophy/trophy00.trp",0,0);
    if (fd<0) return -1;
    unsigned char header[0x60];
    int count=-1;
    char want[16]="";
    if (id>=0) snprintf(want,sizeof(want),"TROP%03d.PNG",id);
    if (runtime_file_read(fd,header,sizeof(header))==(int64_t)sizeof(header) && header[0]==0xDC && header[1]==0xA2) {
        const uint32_t entries=(uint32_t)header[16]<<24|(uint32_t)header[17]<<16|(uint32_t)header[18]<<8|header[19];
        const uint32_t entry_size=(uint32_t)header[20]<<24|(uint32_t)header[21]<<16|(uint32_t)header[22]<<8|header[23];
        count=0;
        for (uint32_t i=0;i<entries && i<512 && entry_size>=48 && entry_size<=256;++i) {
            unsigned char e[64];
            if (runtime_file_pread(fd,e,48,0x60+(int64_t)i*entry_size)!=48) break;
            if (!memcmp(e,"TROP",4) && e[4]>='0' && e[4]<='9' && e[7]=='.' && !memcmp(e+8,"PNG",3)) ++count;
            if (want[0] && !memcmp(e,want,12)) {
                uint64_t at=0, size=0;
                for (int b=0;b<8;++b) { at=at<<8|e[32+b]; size=size<<8|e[40+b]; }
                if (size && size<(4u<<20) && (*png=malloc(size)) &&
                    runtime_file_pread(fd,*png,size,(int64_t)at)==(int64_t)size) *png_size=size;
                else { free(*png); *png=NULL; }
                break;
            }
        }
    }
    runtime_file_close(fd);
    return count;
}

static void put_json_string(FILE *f, const char *s) {
    fputc('"',f);
    for (const unsigned char *p=(const unsigned char *)(s ? s : "");*p;++p) {
        if (*p=='"' || *p=='\\') { fputc('\\',f); fputc(*p,f); }
        else if (*p<0x20) fprintf(f,"\\u%04x",*p);
        else fputc(*p,f);
    }
    fputc('"',f);
}
static const char *grade_word(char g) {
    return g=='P' ? "platinum" : g=='G' ? "gold" : g=='S' ? "silver" : g=='B' ? "bronze" : "unknown";
}

/* The whole list, to a temporary file moved over achievements.json. */
static void ach_save(void) {
    char path[800], temp[820];
    ach_path(path,sizeof(path),"achievements.json");
    snprintf(temp,sizeof(temp),"%s.tmp",path);
    FILE *f=fopen(temp,"wb");
    if (!f) { printf("Achievements: cannot write %s\n",temp); return; }
    fputs("[\n",f);
    for (int i=0;i<ach_total && i<ACH_MAX;++i) {
        char name[32];
        snprintf(name,sizeof(name),"Trophy %d",i);
        fprintf(f,"  {\"id\": %d, \"name\": ",i);
        put_json_string(f,ach_name[i] ? ach_name[i] : name);
        fputs(", \"description\": ",f);
        put_json_string(f,ach_detail[i] ? ach_detail[i] : "");
        fprintf(f,", \"grade\": \"%s\", \"hidden\": %s, \"icon\": \"achievements/TROP%03d.png\", \"unlocked_at\": ",
                grade_word(ach_grade[i]),ach_hidden[i] ? "true" : "false",i);
        if (ach_unlocked[i]) {
            const time_t t=(time_t)ach_unlocked[i];
            struct tm tm;
#ifdef _WIN32
            gmtime_s(&tm,&t);
#else
            gmtime_r(&t,&tm);
#endif
            char when[32];
            strftime(when,sizeof(when),"%Y-%m-%dT%H:%M:%SZ",&tm);
            fprintf(f,"\"%s\"",when);
        } else {
            fputs("null",f);
        }
        fprintf(f,", \"unlocked_unix\": %llu}%s\n",(unsigned long long)ach_unlocked[i],i+1<ach_total ? "," : "");
    }
    fputs("]\n",f);
    const int failed=fclose(f)!=0;
#ifdef _WIN32
    if (failed || !MoveFileExA(temp,path,MOVEFILE_REPLACE_EXISTING)) printf("Achievements: cannot replace %s\n",path);
#else
    if (failed || rename(temp,path)) printf("Achievements: cannot replace %s\n",path);
#endif
}

static void ach_load(void) {
    if (ach_loaded) return;
    ach_loaded=1;
    char path[800], line[4096];
    /* Names, grades: id<TAB>grade<TAB>hidden<TAB>name<TAB>detail (tools/dw8_achievements.py). */
    ach_path(path,sizeof(path),"achievements/trophies.tsv");
    FILE *f=fopen(path,"r");
    int listed=0;
    while (f && fgets(line,sizeof(line),f)) {
        char *fields[5]={0}; int n=0;
        line[strcspn(line,"\r\n")]=0;
        for (char *p=line; n<5; ) { fields[n++]=p; char *tab=strchr(p,'\t'); if (!tab) break; *tab=0; p=tab+1; }
        if (n<2 || fields[0][0]<'0' || fields[0][0]>'9') continue;
        const int id=atoi(fields[0]);
        if (id<0 || id>=ACH_MAX) continue;
        if (id+1>listed) listed=id+1;
        ach_grade[id]=strchr("PGSB",fields[1][0]) ? fields[1][0] : 0;
        if (ach_grade[id]=='P') ach_platinum=id;
        if (n>=3) ach_hidden[id]=fields[2][0]=='1';
        if (n>=4 && *fields[3]) { free(ach_name[id]); ach_name[id]=strdup(fields[3]); }
        if (n>=5 && *fields[4]) { free(ach_detail[id]); ach_detail[id]=strdup(fields[4]); }
    }
    if (f) fclose(f);
    const int pictures=ach_trp(-1,NULL,NULL);
    ach_total=pictures>listed ? pictures : listed;
    if (ach_total>ACH_MAX) ach_total=ACH_MAX;
    if (ach_platinum<0 && ach_total>1) { ach_platinum=0; if (!ach_grade[0]) ach_grade[0]='P'; } /* the usual id */
    /* Unlocked before: "id": N ... "unlocked_unix": T on each line. */
    ach_path(path,sizeof(path),"achievements.json");
    f=fopen(path,"r");
    const int existed=f!=NULL;
    int before=0;
    while (f && fgets(line,sizeof(line),f)) {
        const char *id_at=strstr(line,"\"id\":"), *when=strstr(line,"\"unlocked_unix\":");
        if (!id_at || !when) continue;
        const int id=atoi(id_at+5);
        const unsigned long long t=strtoull(when+16,NULL,10);
        if (id>=0 && id<ACH_MAX && t) { ach_unlocked[id]=t; ++before; if (id+1>ach_total) ach_total=id+1; }
    }
    if (f) fclose(f);
    printf("Achievements: %d trophies, %d unlocked before%s\n",ach_total,before,
           listed ? "" : " (no achievements/trophies.tsv: names are Trophy <id>; tools/dw8_achievements.py)");
    if (!existed && ach_total>0) ach_save(); /* the list for the launcher */
    /* DW8_ACHIEVEMENT_TEST=<id>: that trophy's notice once at start, nothing recorded (a test of
     * the notice; needs achievement_toasts=1). */
    const char *test=getenv("DW8_ACHIEVEMENT_TEST");
    if (test && *test>='0' && *test<='9') {
        const int id=atoi(test);
        if (id>=0 && id<ACH_MAX) {
            char fallback[32];
            snprintf(fallback,sizeof(fallback),"Trophy %d",id);
            unsigned char *png=NULL; uint64_t png_size=0;
            ach_trp(id,&png,&png_size);
            ucgpu_achievement_notice(ach_name[id] ? ach_name[id] : fallback,ach_detail[id] ? ach_detail[id] : "",
                                     ach_grade[id],png,png_size);
            free(png);
            printf("Achievements: test notice for %d (DW8_ACHIEVEMENT_TEST)\n",id);
        }
    }
}

static void ach_record(int id) {
    ach_unlocked[id]=(uint64_t)time(NULL);
    char fallback[32];
    snprintf(fallback,sizeof(fallback),"Trophy %d",id);
    const char *name=ach_name[id] ? ach_name[id] : fallback;
    printf("Achievements: unlocked %d (%s, %s)\n",id,name,grade_word(ach_grade[id]));
    unsigned char *png=NULL; uint64_t png_size=0;
    ach_trp(id,&png,&png_size);
    ucgpu_achievement_notice(name,ach_detail[id] ? ach_detail[id] : "",ach_grade[id],png,png_size);
    free(png);
}

/* sceNpTrophyRegisterContext: the list is read (and achievements.json made) once. */
void runtime_achievements_register(void) {
    pthread_mutex_lock(&ach_lock);
    ach_load();
    pthread_mutex_unlock(&ach_lock);
}

/* sceNpTrophyUnlockTrophy: recorded once; the platinum follows the last other trophy. */
void runtime_achievements_unlock(int32_t id) {
    if (id<0 || id>=ACH_MAX) return;
    pthread_mutex_lock(&ach_lock);
    ach_load();
    if (!ach_unlocked[id]) {
        if (id>=ach_total) ach_total=id+1;
        ach_record(id);
        if (ach_platinum>=0 && ach_platinum!=id && !ach_unlocked[ach_platinum] && ach_total>1) {
            int missing=0;
            for (int i=0;i<ach_total;++i) if (i!=ach_platinum && !ach_unlocked[i]) ++missing;
            if (!missing) ach_record(ach_platinum);
        }
        ach_save();
    }
    pthread_mutex_unlock(&ach_lock);
}
