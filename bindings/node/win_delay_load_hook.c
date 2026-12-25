/* ==========================================================================
 * MSVC Delay-Load Hook for WebR Node-API Native Addon (webr_addon.node)
 *
 * Redirects delayed imports from NODE.EXE to the current host executable
 * (GetModuleHandleA(NULL)), allowing the same prebuilt .node binary to run
 * inside node.exe, electron.exe, bun.exe, or renamed Node hosts on Windows.
 * ========================================================================== */

#if defined(_MSC_VER)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <delayimp.h>
#  include <string.h>

static FARPROC WINAPI webr_node_delay_load_hook(unsigned int event, PDelayLoadInfo info) {
    if (event != dliNotePreLoadLibrary) {
        return NULL;
    }
    if (info != NULL && info->szDll != NULL && _stricmp(info->szDll, "node.exe") == 0) {
        return (FARPROC)GetModuleHandleA(NULL);
    }
    return NULL;
}

const PfnDliHook __pfnDliNotifyHook2 = webr_node_delay_load_hook;
#endif
