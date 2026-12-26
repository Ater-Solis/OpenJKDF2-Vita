#include "Win95/Window.h"

#include "Win95/stdGdi.h"
#include "Platform/std3D.h"
#include "Main/Main.h"
#include "Main/jkMain.h"
#include "Main/jkGame.h"
#include "Gui/jkGUI.h"
#include "Win95/stdDisplay.h"
#include "World/jkPlayer.h"
#include "Platform/stdControl.h"
#include "stdPlatform.h"
#include "Devices/sithConsole.h"
#include "Platform/wuRegistry.h"
#include "Gui/jkGUIRend.h"

#ifdef TARGET_VITA

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/kernel/processmgr.h>
#include <string.h>

#define VITA_SCREEN_W 960
#define VITA_SCREEN_H 544

int Window_lastXRel = 0;
int Window_lastYRel = 0;
int Window_lastSampleTime = 0;
int Window_lastSampleMs = 0;
int Window_bMouseLeft = 0;
int Window_bMouseRight = 0;
int Window_resized = 0;
int Window_mouseX = 320;
int Window_mouseY = 240;
int Window_mouseWheelX = 0;
int Window_mouseWheelY = 0;
int Window_lastMouseX = 320;
int Window_lastMouseY = 240;
int Window_xPos = 0;
int Window_yPos = 0;
int last_jkGame_isDDraw = 0;
int Window_menu_mouseX = 320;
int Window_menu_mouseY = 240;
extern int Window_needsRecreate;
int Window_bFlipRequested = 0;

static uint32_t s_prevGuiButtons = 0;

void Window_Main_Loop()
{
    jkMain_GuiAdvance();
    Window_msg_main_handler(g_hWnd, WM_PAINT, 0, 0);
}

int Window_Main_Linux(int argc, char** argv)
{
    char cmdLine[1024];
    int result;

    cmdLine[0] = '\0';

    g_handler_count = 0;
    g_thing_two_some_dialog_count = 0;
    g_should_exit = 0;
    g_window_not_destroyed = 0;
    g_hInstance = 0;
    g_nShowCmd = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strlen(cmdLine) + strlen(argv[i]) + 2 < sizeof(cmdLine))
        {
            strcat(cmdLine, argv[i]);
            strcat(cmdLine, " ");
        }
    }
    stdPlatform_Printf("cmdline: %s\n", cmdLine);

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    Window_xSize = VITA_SCREEN_W;
    Window_ySize = VITA_SCREEN_H;
    Window_resized = 1;

    result = Main_Startup(cmdLine);

#ifdef VITA_DEBUG_LOG
    {
#ifdef VITA_MOTS_BUILD
        FILE* lf = fopen("ux0:data/openjkmots/vita_debug.log", "a");
#else
        FILE* lf = fopen("ux0:data/openjkdf2/vita_debug.log", "a");
#endif
        if (lf) {
            fprintf(lf, "Main_Startup('%s') -> %d\n", cmdLine, result);
            fclose(lf);
        }
    }
#endif

    int fullscreen = wuRegistry_GetBool("Window_isFullscreen", 1);
    int hidpi = wuRegistry_GetBool("Window_isHiDpi", 0);
    Window_SetFullscreen(fullscreen);
    Window_SetHiDpi(hidpi);
    Window_resized = 1;
    Window_xSize = VITA_SCREEN_W;
    Window_ySize = VITA_SCREEN_H;

    if (!result)
        return result;

    std3D_FreeResources();
    g_window_not_destroyed = 1;

    Window_msg_main_handler(g_hWnd, WM_CREATE, 0, 0);
    Window_msg_main_handler(g_hWnd, WM_ACTIVATE, 2, 0);
    Window_msg_main_handler(g_hWnd, WM_ACTIVATEAPP, 1, 0);
    Window_msg_main_handler(g_hWnd, WM_SHOWWINDOW, 0, 0);
    Window_msg_main_handler(g_hWnd, WM_PAINT, 0, 0);

    while (!g_should_exit)
    {
        Window_Main_Loop();
    }

    if (jkPlayer_bHasLoadedSettingsOnce)
    {
        jkPlayer_WriteConf(jkPlayer_playerShortName);
    }

    Main_Shutdown();
    return 1;
}

int Window_DefaultHandler(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam, void* unused)
{
    (void)hWnd;
    (void)Msg;
    (void)wParam;
    (void)lParam;
    (void)unused;
    return 0;
}

int Window_ShowCursorUnwindowed(int a1)
{
    return stdControl_ShowMouseCursor(a1);
}

extern int  stdControl_VitaIsImeActive(void);
extern void stdControl_VitaUpdateIme(void);
extern void stdControl_VitaForceShowKeyboard(void);

static void Window_VitaPollGui(void)
{
    // Pump native Vita IME on-screen keyboard first; swallow pad input while OSK is open
    stdControl_VitaUpdateIme();
    if (stdControl_VitaIsImeActive())
        return;

    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0)
    {
        uint32_t pressed = pad.buttons & ~s_prevGuiButtons;
        // Update edge state BEFORE dispatching handlers (menus can re-enter this loop)
        s_prevGuiButtons = pad.buttons;

        // Start -> Escape (pause menu in gameplay, back in menus, skip cutscenes)
        if (pressed & SCE_CTRL_START)
        {
            Window_msg_main_handler(g_hWnd, WM_KEYFIRST, VK_ESCAPE, 0);
            Window_msg_main_handler(g_hWnd, WM_CHAR, VK_ESCAPE, 0);
        }

        if (!jkGame_isDDraw)
        {
            // Circle -> Escape / Back in menus & skip cutscenes
            if (pressed & SCE_CTRL_CIRCLE)
            {
                Window_msg_main_handler(g_hWnd, WM_KEYFIRST, VK_ESCAPE, 0);
                Window_msg_main_handler(g_hWnd, WM_CHAR, VK_ESCAPE, 0);
            }

            // Cross skips cutscenes when a cutscene is playing (in menus, jkGuiRend_UpdateController
            // handles Cross via KEY_JOY1_B1 to activate the focused button)
            if (jkCutscene_isRendering && (pressed & SCE_CTRL_CROSS))
            {
                Window_msg_main_handler(g_hWnd, WM_KEYFIRST, VK_ESCAPE, 0);
                Window_msg_main_handler(g_hWnd, WM_CHAR, VK_ESCAPE, 0);
            }

            // Triangle -> Manually open Vita on-screen keyboard for any text box
            if (pressed & SCE_CTRL_TRIANGLE)
            {
                stdControl_VitaForceShowKeyboard();
            }
        }
    }
}

int Window_MessageLoop()
{
    jkGuiRend_UpdateController();
    Window_SdlUpdate();

    if (Window_bFlipRequested)
    {
        Window_msg_main_handler(g_hWnd, WM_PAINT, 0, 0);
        Window_bFlipRequested = 0;
    }
    return 0;
}

void Window_SdlUpdate()
{
    if (Main_bHeadless)
        return;

    Window_VitaPollGui();

    if (!jkGame_isDDraw)
    {
        std3D_StartScene();
        std3D_DrawMenu();
        std3D_EndScene();

        if (Window_needsRecreate)
        {
            std3D_PurgeEntireTextureCache();
            Window_resized = 1;
            Window_needsRecreate = 0;
        }
    }
    else
    {
        if (jkGame_isDDraw != last_jkGame_isDDraw)
        {
            Window_menu_mouseX = Window_mouseX;
            Window_menu_mouseY = Window_mouseY;
            Window_lastXRel = 0;
            Window_lastYRel = 0;
        }
    }

    last_jkGame_isDDraw = jkGame_isDDraw;
}

void Window_SdlVblank()
{
    // sceDisplayWaitVblankStart is handled inside sceGxm swap callback
}

#endif // TARGET_VITA
