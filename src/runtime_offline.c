/* System features Dynasty Warriors 8 calls that a PC port has no counterpart for: broadcasting,
 * video recording, screenshots, PSN social features and their dialogs. They behave as on a PS4
 * that is offline: dialogs open and finish cancelled, PSN requests fail signed out, the
 * broadcast/recording/screenshot settings are accepted and do nothing. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define NP_ERROR_SIGNED_OUT ((int32_t)0x80550006)
#define DIALOG_NOT_INITIALIZED ((int32_t)0x80B80003)
#define DIALOG_ALREADY_INITIALIZED ((int32_t)0x80B80004)
#define DIALOG_ARG_NULL ((int32_t)0x80B80005)
#define DIALOG_NOT_FINISHED ((int32_t)0x80B80009)
#define CONTENT_EXPORT_UNAVAILABLE ((int32_t)0x809D3001)
#define DISC_MAP_NO_BITMAP_INFO ((int32_t)0x81100004)
#define RTC_INVALID_VALUE ((int32_t)0x80B50002)
enum { DIALOG_NONE, DIALOG_INITIALIZED, DIALOG_RUNNING, DIALOG_FINISHED };
enum { RESULT_USER_CANCELED=1 };

static ABI int32_t ok(void) { return 0; }
static ABI int32_t signed_out(void) { return NP_ERROR_SIGNED_OUT; }
static int32_t next_id=1;
static ABI int32_t new_id(void) { return __atomic_add_fetch(&next_id,1,__ATOMIC_RELAXED); }

/* ---- Dialogs nothing is shown for: they finish at once, cancelled by the user. ---- */
typedef struct { const char *name; int status; } Dialog;
static Dialog dialogs[]={{"GameCustomDataDialog",0},{"InvitationDialog",0},{"WebBrowserDialog",0},
                         {"NpSnsFacebookDialog",0}};
static int32_t dialog_init(int i) {
    if (dialogs[i].status) return DIALOG_ALREADY_INITIALIZED;
    dialogs[i].status=DIALOG_INITIALIZED; return 0;
}
static int32_t dialog_term(int i) {
    if (!dialogs[i].status) return DIALOG_NOT_INITIALIZED;
    dialogs[i].status=DIALOG_NONE; return 0;
}
static int32_t dialog_open(int i) {
    if (!dialogs[i].status) return DIALOG_NOT_INITIALIZED;
    printf("Runtime: %s opened; finished as cancelled (not available in this port)\n",dialogs[i].name);
    dialogs[i].status=DIALOG_FINISHED; return 0;
}
static int32_t dialog_close(int i) {
    if (!dialogs[i].status) return DIALOG_NOT_INITIALIZED;
    dialogs[i].status=DIALOG_FINISHED; return 0;
}
static int32_t dialog_result(int i,int32_t *result) {
    if (dialogs[i].status!=DIALOG_FINISHED) return DIALOG_NOT_FINISHED;
    if (!result) return DIALOG_ARG_NULL;
    *result=RESULT_USER_CANCELED; /* first field of every dialog result: the common result */
    return 0;
}
#define DIALOG(tag,i) \
    static ABI int32_t tag##_init(void) { return dialog_init(i); } \
    static ABI int32_t tag##_term(void) { return dialog_term(i); } \
    static ABI int32_t tag##_open(const void *p) { (void)p; return dialog_open(i); } \
    static ABI __attribute__((unused)) int32_t tag##_close(void) { return dialog_close(i); } \
    static ABI int32_t tag##_status(void) { return dialogs[i].status; } \
    static ABI int32_t tag##_result(int32_t *r) { return dialog_result(i,r); }
DIALOG(custom,0) DIALOG(invite,1) DIALOG(browser,2) DIALOG(facebook,3)

/* ---- Live streaming: never on air, no viewer messages. ---- */
static ABI int32_t stream_status(void *status) {
    if (status) memset(status,0,72); /* OrbisGameLiveStreamingStatus: isOnAir, spectators, user, reserved */
    return 0;
}
static ABI int32_t stream_message_count(uint32_t type,uint32_t *count) {
    (void)type;
    if (count) *count=0;
    return 0;
}

/* ---- PSN utilities: requests are created, every result is "signed out". ---- */
static ABI int32_t poll_signed_out(int32_t request,int32_t *result) {
    (void)request;
    if (result) *result=NP_ERROR_SIGNED_OUT;
    return 0; /* finished */
}

/* ---- Small system services ---- */
static ABI int32_t user_color(int32_t user,int32_t *color) {
    (void)user;
    if (color) *color=0; /* blue */
    return 0;
}
static ABI int32_t tick_add_minutes(uint64_t *out,const uint64_t *in,int64_t minutes) {
    if (!out || !in) return RTC_INVALID_VALUE;
    *out=*in+(uint64_t)(minutes*60*1000000); /* ticks are microseconds */
    return 0;
}
static ABI int32_t parse_date_time(uint64_t *tick,const char *text) {
    (void)tick; (void)text;
    return RTC_INVALID_VALUE; /* only online event dates use it */
}
static ABI int32_t content_export_unavailable(void) { return CONTENT_EXPORT_UNAVAILABLE; }
/* libSceDiscMap's unnamed query (NID ioKMruft1ek): no disc layout information. */
static ABI int32_t disc_map_query(void) { return DISC_MAP_NO_BITMAP_INFO; }

static const RuntimeExport exports[]={
    {"sceGameCustomDataDialogInitialize",custom_init}, {"sceGameCustomDataDialogTerminate",custom_term},
    {"sceGameCustomDataDialogOpen",custom_open}, {"sceGameCustomDataDialogUpdateStatus",custom_status},
    {"sceGameCustomDataDialogGetResult",custom_result},
    {"sceInvitationDialogInitialize",invite_init}, {"sceInvitationDialogOpen",invite_open},
    {"sceInvitationDialogUpdateStatus",invite_status}, {"sceInvitationDialogGetResult",invite_result},
    {"sceInvitationDialogTerminate",invite_term},
    {"sceWebBrowserDialogInitialize",browser_init}, {"sceWebBrowserDialogTerminate",browser_term},
    {"sceWebBrowserDialogOpen",browser_open}, {"sceWebBrowserDialogClose",browser_close},
    {"sceWebBrowserDialogUpdateStatus",browser_status}, {"sceWebBrowserDialogGetResult",browser_result},
    {"sceNpSnsFacebookDialogInitialize",facebook_init}, {"sceNpSnsFacebookDialogTerminate",facebook_term},
    {"sceNpSnsFacebookDialogOpen",facebook_open}, {"sceNpSnsFacebookDialogGetResult",facebook_result},
    {"sceNpSnsFacebookDialogUpdateStatus",facebook_status}, {"sceNpSnsFacebookDialogClose",facebook_close},

    {"sceGameLiveStreamingInitialize",ok}, {"sceGameLiveStreamingTerminate",ok},
    {"sceGameLiveStreamingEnableLiveStreaming",ok}, {"sceGameLiveStreamingPermitLiveStreaming",ok},
    {"sceGameLiveStreamingPermitServerSideRecording",ok}, {"sceGameLiveStreamingSetMaxBitrate",ok},
    {"sceGameLiveStreamingEnableSocialFeedback",ok},
    {"sceGameLiveStreamingClearPresetSocialFeedbackCommands",ok},
    {"sceGameLiveStreamingClearSocialFeedbackMessages",ok},
    {"sceGameLiveStreamingSetPresetSocialFeedbackCommands",ok},
    {"sceGameLiveStreamingSetPresetSocialFeedbackCommandsDescription",ok},
    {"sceGameLiveStreamingGetCurrentStatus",stream_status},
    {"sceGameLiveStreamingGetSocialFeedbackMessagesCount",stream_message_count},
    {"sceGameLiveStreamingGetSocialFeedbackMessages",ok},

    {"sceVideoRecordingOpen",ok}, {"sceVideoRecordingClose",ok}, {"sceVideoRecordingSetInfo",ok},
    {"sceVideoRecordingStart",ok}, {"sceVideoRecordingStop",ok}, {"sceVideoRecordingGetStatus",ok},
    {"sceScreenShotEnable",ok}, {"sceScreenShotDisable",ok}, {"sceScreenShotSetParam",ok},
    {"sceScreenShotSetOverlayImage",ok},
    {"sceContentExportInit",ok}, {"sceContentExportTerm",ok}, {"sceContentExportCancel",ok},
    {"sceContentExportFinish",ok}, {"sceContentExportStart",content_export_unavailable},
    {"sceContentExportFromFile",content_export_unavailable},

    {"sceNpInGameMessageInitialize",new_id}, {"sceNpInGameMessageTerminate",ok},
    {"sceNpInGameMessageCreateHandle",new_id}, {"sceNpInGameMessageDeleteHandle",ok},
    {"sceNpInGameMessagePrepare",signed_out}, {"sceNpInGameMessageSendData",signed_out},
    {"sceNpSnsFacebookCreateRequest",new_id}, {"sceNpSnsFacebookDeleteRequest",ok},
    {"sceNpSnsFacebookGetAccessToken",signed_out},
    {"sceNpBandwidthTestInitStart",signed_out}, {"sceNpBandwidthTestGetStatus",signed_out},
    {"sceNpBandwidthTestShutdown",ok}, {"sceNpLookupCreateRequest",new_id},
    {"sceNpWordFilterCreateTitleCtx",new_id}, {"sceNpWordFilterDeleteTitleCtx",ok},
    {"sceNpWordFilterCreateRequest",new_id}, {"sceNpWordFilterCreateAsyncRequest",new_id},
    {"sceNpWordFilterDeleteRequest",ok}, {"sceNpWordFilterAbortRequest",ok},
    {"sceNpWordFilterPollAsync",poll_signed_out},
    {"sceNpWordFilterCensorComment",signed_out}, {"sceNpWordFilterSanitizeComment",signed_out},

    {"scePlayGoClose",ok}, {"scePlayGoTerminate",ok}, {"scePlayGoSetToDoList",ok},
    {"sceRtcTickAddMinutes",tick_add_minutes}, {"sceRtcParseDateTime",parse_date_time},
    {"sceSystemServiceDisableMusicPlayer",ok}, {"sceSystemServiceReenableMusicPlayer",ok},
    {"sceUserServiceGetUserColor",user_color}, {"sceVoiceSetMuteFlag",ok},
    {"sceAppContentAddcontUnmount",ok}, {"sceAudioOutSetMixLevelPadSpk",ok},

};
uintptr_t runtime_offline_resolve(const char *name) {
    if (runtime_same_nid(name,"ioKMruft1ek")) return (uintptr_t)disc_map_query;
    return RUNTIME_LOOKUP(exports,name);
}
