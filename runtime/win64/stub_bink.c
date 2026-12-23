/* bink2w64.dll (delay-loaded, 22 functions) for the first boot: no video.
 * BinkOpen returns NULL, which the game treats as a missing/unplayable movie
 * and skips (intro logos, cutscenes). The setup calls succeed so the movie
 * system initialises. Later the uploaded bink2w64.dll (KERNEL32 86, USER32 8,
 * ole32 4, WINMM 10 imports) is lifted like binkw32 was for the 32-bit ports,
 * and this file goes away. */
#include "win64_shim.h"

static void *w64_BinkOpen(const char *name, uint32_t flags) { (void)flags; w64_log("bink: skip %s", name ? name : "?"); return NULL; }
static const char *w64_BinkGetError(void) { return "Bink video is disabled in this build"; }
static void w64_BinkSetMemory(void *a, void *f) { (void)a; (void)f; }
static void w64_BinkSetIO(void *io) { (void)io; }
static int  w64_BinkSetSoundSystem(void *open, uintptr_t param) { (void)open; (void)param; return 1; }
/* BinkOpenXAudio2 is the "open" callback passed to BinkSetSoundSystem; it is
 * only ever called by Bink itself. */
static int  w64_BinkOpenXAudio2(uintptr_t param) { (void)param; return 0; }
static void w64_BinkSetSoundTrack(uint32_t n, uint32_t *tracks) { (void)n; (void)tracks; }
/* Everything that takes a HBINK: never reached with a NULL handle, but safe. */
static int  w64_BinkNop1(void *h) { (void)h; return 0; }
static int  w64_BinkNop2(void *h, uintptr_t a) { (void)h; (void)a; return 0; }
static int  w64_BinkNop3(void *h, uintptr_t a, uintptr_t b) { (void)h; (void)a; (void)b; return 0; }
static int  w64_BinkMultiOk(void *hs, uint32_t n) { (void)hs; (void)n; return 1; }

#define F(name, fn) { "bink2w64.dll", name, (W64Fn)fn }
const W64Shim w64_bink_shims[] = {
    F("BinkOpen", w64_BinkOpen), F("BinkGetError", w64_BinkGetError), F("BinkSetMemory", w64_BinkSetMemory),
    F("BinkSetIO", w64_BinkSetIO), F("BinkSetSoundSystem", w64_BinkSetSoundSystem), F("BinkOpenXAudio2", w64_BinkOpenXAudio2),
    F("BinkSetSoundTrack", w64_BinkSetSoundTrack),
    F("BinkClose", w64_BinkNop1), F("BinkDoFrame", w64_BinkNop1), F("BinkNextFrame", w64_BinkNop1), F("BinkWait", w64_BinkNop1),
    F("BinkShouldSkip", w64_BinkNop1), F("BinkPause", w64_BinkNop2), F("BinkSetWillLoop", w64_BinkNop2),
    F("BinkGetFrameBuffersInfo", w64_BinkNop2), F("BinkRegisterFrameBuffers", w64_BinkNop2),
    F("BinkSetSpeakerVolumes", w64_BinkNop3), F("BinkStartAsyncThread", w64_BinkNop3),
    F("BinkDoFrameAsyncMulti", w64_BinkNop3), F("BinkDoFrameAsyncWait", w64_BinkNop3),
    F("BinkRequestStopAsyncThreadsMulti", w64_BinkMultiOk), F("BinkWaitStopAsyncThreadsMulti", w64_BinkMultiOk),
    { NULL, NULL, NULL }
};
