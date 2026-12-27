/* Offline AppContent provider for the configured base-game profile.
 * Add-on content: DW8_DLC_DIR=<folder> lists one installed add-on per subfolder that holds
 * USRDIR/DLC/INFO (the player's own DLC, converted from their PC copy by tools/dw8_dlc.py). The
 * subfolder name is the entitlement label (16 characters at most). AddcontMount maps
 * /addcont<N> onto the subfolder. Unset: no add-ons, as before. No downloads or licensing. */
#include "runtime.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#define INVALID_ID ((int32_t)0x805a1000)
#define NOT_LOADED ((int32_t)0x805a1001)
#define PARAMETER ((int32_t)0x80d90002)
#define BUSY ((int32_t)0x80d90003)
static unsigned refs, initialized, configured;
static uint32_t parameters[5];
static unsigned queries, lists;
void runtime_content_configure(const uint32_t values[5]) {
    if (refs || initialized || (values[0]!=1 && values[0]!=3)) {
        fputs("ERROR: invalid or late content profile\n",stderr); exit(1);
    }
    memcpy(parameters,values,sizeof(parameters)); configured=1;
}
static void require_provider(void) {
    if (!configured) { fputs("STOP: AppContent needs --content-profile\n",stderr); exit(21); }
}
/* System modules: every library this eboot imports is provided by the host
 * runtime, so loading one only tracks a reference count. AppContent (0xb4)
 * additionally requires the configured content profile. */
static unsigned module_refs[0x10000];
static ABI int32_t module_load(uint16_t id) {
    if (!id) return INVALID_ID;
    if (id==0xb4) require_provider();
    if (module_refs[id]==UINT32_MAX) { fputs("STOP: module reference overflow\n",stderr); exit(21); }
    ++module_refs[id];
    if (id==0xb4) { refs=module_refs[id]; printf("Runtime: AppContent host provider loaded; references=%u\n",refs); }
    else printf("Runtime: system module 0x%x loaded (host implementation)\n",id);
    return 0;
}
static ABI int32_t module_loaded(uint16_t id) {
    if (!id) return INVALID_ID;
    return module_refs[id] ? 0 : NOT_LOADED;
}
static ABI int32_t module_unload(uint16_t id) {
    int32_t result=module_loaded(id);
    if (result) return result;
    --module_refs[id];
    if (id==0xb4) { refs=module_refs[id]; if (!refs) initialized=0; }
    return 0;
}
static void require_loaded(void) {
    require_provider();
    if (!refs) { fputs("STOP: AppContent called before module load\n",stderr); exit(21); }
}
static ABI int32_t content_init(const unsigned char *init,unsigned char *boot) {
    require_loaded();
    if (!init || !boot) return PARAMETER;
    if (initialized) return BUSY;
    /* Only the reserved-zero init profile is implemented. */
    for (unsigned i=0;i<32;++i) if (init[i]) return PARAMETER;
    memset(boot,0,40); initialized=1;
    puts("Runtime: AppContent initialized; offline base-game profile, no mounted add-ons");
    return 0;
}
static void require_initialized(void) {
    require_loaded();
    if (!initialized) { fputs("STOP: AppContent query before initialization\n",stderr); exit(21); }
}
static ABI int32_t param_int(uint32_t id,int32_t *out) {
    require_initialized();
    if (id>4 || !out) return PARAMETER;
    memcpy(out,&parameters[id],4); ++queries;
    printf("Runtime: AppContent parameter %u = %d\n",id,*out);
    return 0;
}
/* ---- Add-on content from DW8_DLC_DIR ---- */
#define MAX_ADDONS 64
#define ADDCONT_NOT_FOUND ((int32_t)0x80d90005)
typedef struct { char label[17]; char host[512]; } Addon;
static Addon addons[MAX_ADDONS];
static unsigned addon_count, addons_scanned;
static int label_cmp(const void *a,const void *b) { return strcmp(((const Addon*)a)->label,((const Addon*)b)->label); }
static void scan_addons(void) {
    if (addons_scanned) return;
    addons_scanned=1;
    const char *root=getenv("DW8_DLC_DIR");
    if (!root || !*root) return;
    DIR *d=opendir(root);
    if (!d) { printf("Runtime: DW8_DLC_DIR %s cannot be opened; no add-ons\n",root); return; }
    struct dirent *e;
    while ((e=readdir(d)) && addon_count<MAX_ADDONS) {
        if (e->d_name[0]=='.' || strlen(e->d_name)>16) continue;
        char info[1024]; struct stat s;
        snprintf(info,sizeof(info),"%s/%s/USRDIR/DLC/INFO",root,e->d_name);
        if (stat(info,&s) || !S_ISDIR(s.st_mode)) continue;
        Addon *a=&addons[addon_count++];
        snprintf(a->label,sizeof(a->label),"%s",e->d_name);
        snprintf(a->host,sizeof(a->host),"%s/%s",root,e->d_name);
    }
    closedir(d);
    qsort(addons,addon_count,sizeof(*addons),label_cmp);
    for (unsigned i=0;i<addon_count;++i) printf("Runtime: add-on %u: %s (%s)\n",i,addons[i].label,addons[i].host);
}
static ABI int32_t addon_list(uint32_t service,void *list,uint32_t capacity,uint32_t *hits) {
    require_initialized();
    if (service) { fputs("STOP: nonzero AppContent service label unsupported\n",stderr); exit(21); }
    if ((!capacity || !list) && !hits) return PARAMETER;
    scan_addons();
    /* SceAppContentAddcontInfo: entitlement label (17 bytes + 3 padding), status (4 = installed).
     * Never touch list slots past the ones filled. */
    unsigned n=0;
    if (list && capacity) {
        n=capacity<addon_count ? capacity : addon_count;
        for (unsigned i=0;i<n;++i) {
            unsigned char *p=(unsigned char*)list+24*i;
            memset(p,0,24); memcpy(p,addons[i].label,strlen(addons[i].label));
            uint32_t installed=4; memcpy(p+20,&installed,4);
        }
    }
    if (hits) *hits=list && capacity ? n : addon_count;
    ++lists; return 0;
}
static ABI int32_t addon_mount(uint32_t service,const char *label,char *mount_point) {
    require_initialized();
    if (!label || !mount_point) return PARAMETER;
    (void)service;
    scan_addons();
    for (unsigned i=0;i<addon_count;++i) if (!strncmp(addons[i].label,label,17)) {
        char guest[16]; snprintf(guest,sizeof(guest),"/addcont%u",i);
        if (runtime_file_mount(guest,addons[i].host)) return ADDCONT_NOT_FOUND;
        memset(mount_point,0,16); memcpy(mount_point,guest,strlen(guest));
        printf("Runtime: add-on %s mounted at %s\n",addons[i].label,guest);
        return 0;
    }
    return ADDCONT_NOT_FOUND;
}
static ABI int32_t addon_unmount(const char *mount_point) {
    if (!mount_point) return PARAMETER;
    char guest[17]; memcpy(guest,mount_point,16); guest[16]=0;
    if (!strncmp(guest,"/addcont",8)) runtime_file_unmount(guest);
    return 0;
}
uintptr_t runtime_content_resolve(const char *name) {
    if (!strcmp(name,"g8cM39EUZ6o#M#N")) return (uintptr_t)module_load;
    if (!strcmp(name,"fMP5NHUOaMk#M#N")) return (uintptr_t)module_loaded;
    if (!strcmp(name,"eR2bZFAAU0Q#M#N")) return (uintptr_t)module_unload;
    if (!strcmp(name,"R9lA82OraNs#c#d")) return (uintptr_t)content_init;
    if (!strcmp(name,"99b82IKXpH4#c#d")) return (uintptr_t)param_int;
    if (!strcmp(name,"xnd8BJzAxmk#c#d")) return (uintptr_t)addon_list;
    if (!strcmp(name,"VANhIWcqYak#c#d")) return (uintptr_t)addon_mount;
    if (!strcmp(name,"3rHWaV-1KC4#c#d")) return (uintptr_t)addon_unmount;
    return 0;
}
void runtime_content_report(void) {
    printf("Runtime: AppContent references=%u, initialized=%u, parameter queries=%u, list queries=%u\n",refs,initialized,queries,lists);
}
