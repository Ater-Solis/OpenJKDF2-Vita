// PlayStation Vita dual-analog input backend for OpenJKDF2.
//
// Shared key/axis state tables live in src/Platform/Common/stdControl.c.
// Maps Vita controls cleanly for both DF2 and Mysteries of the Sith:
//   - Left Stick:  Move Forward/Back & Strafe Left/Right (AXIS_JOY1_X/Y)
//   - Right Stick: Turn Left/Right & Pitch Up/Down (AXIS_MOUSE_X/Y)
//   - R Trigger:   Primary Fire (KEY_MOUSE_B1 / KEY_JOY1_B1)
//   - L Trigger:   Secondary Fire / Alt-Fire (KEY_MOUSE_B2 / KEY_JOY1_B2)
//   - Cross:       Jump (DIK_SPACE / KEY_JOY1_B3)
//   - Circle:      Crouch (DIK_C / KEY_JOY1_B4)
//   - Square:      Activate / Use (DIK_E / KEY_JOY1_B5)
//   - Triangle:    Next Weapon (DIK_TAB / KEY_JOY1_B6)
//   - D-Pad:       Force Power / Inventory / Menu navigation (KEY_JOY1_H*)
//   - Select:      Toggle First/Third Person Camera (DIK_1)

#include "Platform/stdControl.h"

#include "Devices/sithControl.h"
#include "Dss/sithGamesave.h"
#include "Gui/jkGUIRend.h"
#include "Win95/Window.h"
#include "stdPlatform.h"
#include "jk.h"

#include <psp2/ctrl.h>
#include <psp2/common_dialog.h>
#include <psp2/ime_dialog.h>
#include <psp2/apputil.h>
#include <string.h>

const uint8_t stdControl_aSdlToDik[256] = { 0 };

static uint32_t stdControl_aJoystickQuirks[JK_NUM_JOYSTICKS] = { 0 };
uint8_t stdControl_aDebounce[JK_NUM_KEYS];
int stdControl_bControllerEscapeKey = 0;
int stdControl_bControllerEscapeKey_last = 0;
static int stdControl_aJoystickNumAxes[JK_NUM_JOYSTICKS] = { 0 };
static int stdControl_bKeyboardBeingShown = 0;

void stdControl_SetSDLKeydown(int keyNum, int bDown, uint32_t readTime)
{
    if (keyNum < 0 || keyNum >= 256)
        return;
    if (!stdControl_aSdlToDik[keyNum])
        return;
    stdControl_UpdateKeyState(stdControl_aSdlToDik[keyNum], bDown, readTime);
}

void stdControl_FreeSdlJoysticks()
{
    for (int i = 0; i < JK_NUM_JOYSTICKS; i++) {
        stdControl_aJoystickExists[i] = 0;
        stdControl_aJoystickMaxButtons[i] = 0;
        stdControl_aJoystickEnabled[i] = 0;
        stdControl_aJoystickQuirks[i] = 0;
        stdControl_aJoystickNumAxes[i] = 0;
    }
}

int stdControl_Startup()
{
    _memset(stdControl_aKeyIdleTimes, 0, sizeof(int) * JK_NUM_KEYS);
    _memset(stdControl_aKeyInfo, 0, sizeof(int) * JK_NUM_KEYS);
    _memset(stdControl_aAxes, 0, sizeof(stdControlJoystickEntry) * JK_NUM_AXES);
    _memset(stdControl_aAxisStates, 0, sizeof(int) * JK_NUM_AXES);
    _memset(stdControl_aDebounce, 0, sizeof(stdControl_aDebounce));

    for (int i = 0; i < JK_NUM_JOYSTICKS; i++) {
        stdControl_aJoystickExists[i] = 0;
        stdControl_aJoystickMaxButtons[i] = 0;
        stdControl_aJoystickEnabled[i] = 0;
        stdControl_aJoystickNumAxes[i] = 0;
    }

    // Register PS Vita built-in twin-stick gamepad as joystick 0 at startup so
    // sithControl_MapDefaultsJoystick() binds all 4 axes & 18 buttons automatically.
    stdControl_aJoystickExists[0] = 1;
    stdControl_aJoystickEnabled[0] = 1;
    stdControl_aJoystickNumAxes[0] = 4;
    stdControl_aJoystickMaxButtons[0] = 18;
    stdControl_bReadJoysticks = 1;

    stdControl_RegisterAxis(AXIS_JOY1_X, -0x7FFF, 0x7FFF, 0.14);
    stdControl_RegisterAxis(AXIS_JOY1_Y, -0x7FFF, 0x7FFF, 0.14);
    stdControl_RegisterAxis(AXIS_JOY1_Z, -0x7FFF, 0x7FFF, 0.14);
    stdControl_RegisterAxis(AXIS_JOY1_R, -0x7FFF, 0x7FFF, 0.14);

    stdControl_RegisterAxis(AXIS_MOUSE_X, -250, 250, 0.0);
    stdControl_RegisterAxis(AXIS_MOUSE_Y, -200, 200, 0.0);
    stdControl_RegisterAxis(AXIS_MOUSE_Z, -20, 20, 0.0);

    stdControl_Reset();
    stdControl_bStartup = 1;
    return 1;
}

void stdControl_Shutdown()
{
    stdControl_FreeSdlJoysticks();
    stdControl_bStartup = 0;
}

int stdControl_Open()
{
    stdControl_bOpen = 1;
    stdControl_bControlsActive = 1;
    return 1;
}

int stdControl_Close()
{
    if (!stdControl_bOpen)
        return 0;
    stdControl_bControlsActive = 0;
    stdControl_bOpen = 0;
    return 1;
}

void stdControl_Flush()
{
    stdControl_curReadTime = stdPlatform_GetTimeMsec();
}

void stdControl_SetActivation(int a)
{
    if (stdControl_bOpen) {
        stdControl_bControlsActive = a ? 1 : 0;
        stdControl_ShowMouseCursor(a ? 0 : 1);
    }
}

static int _cursorState = 0;
int stdControl_ShowMouseCursor(int a)
{
    _cursorState += a ? 1 : -1;
    return _cursorState;
}

void stdControl_ToggleMouse()
{
    stdControl_bReadMouse = !stdControl_bReadMouse;
    stdControl_ShowMouseCursor(!stdControl_bReadMouse);
}

void stdControl_InitSdlJoysticks() {}

// Native PS Vita On-Screen Keyboard (SceImeDialog)
static int s_imeInittedConfig = 0;
static int s_imeActive = 0;
static int s_imeDismissedForFocus = 0;
static SceWChar16 s_imeTitle[32];
static SceWChar16 s_imeInitText[64];
static SceWChar16 s_imeInputBuf[128];

int stdControl_VitaIsImeActive(void)
{
    return s_imeActive;
}

static void vita_open_ime_internal(const char16_t* initText)
{
    if (s_imeActive)
        return;

    if (!s_imeInittedConfig) {
        SceCommonDialogConfigParam cfg;
        sceCommonDialogConfigParamInit(&cfg);
        sceCommonDialogSetConfigParam(&cfg);
        s_imeInittedConfig = 1;
    }

    const char* titleAscii = "Enter Text";
    int i = 0;
    while (titleAscii[i] && i < 31) {
        s_imeTitle[i] = (SceWChar16)titleAscii[i];
        i++;
    }
    s_imeTitle[i] = 0;
    memset(s_imeInitText, 0, sizeof(s_imeInitText));
    memset(s_imeInputBuf, 0, sizeof(s_imeInputBuf));

    // Pre-fill Vita OSK with the focused textbox's existing text (e.g. savefile / profile name)
    if (initText) {
        for (int k = 0; k < 31 && initText[k]; k++) {
            s_imeInitText[k] = (SceWChar16)initText[k];
        }
    }

    SceImeDialogParam param;
    sceImeDialogParamInit(&param);
    param.supportedLanguages = 0;
    param.languagesForced    = SCE_FALSE;
    param.type               = SCE_IME_TYPE_BASIC_LATIN;
    param.option             = 0;
    param.dialogMode         = SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL;
    param.textBoxMode        = SCE_IME_DIALOG_TEXTBOX_MODE_DEFAULT;
    param.title              = s_imeTitle;
    param.maxTextLength      = 32;
    param.initialText        = s_imeInitText;
    param.inputTextBuffer    = s_imeInputBuf;

    if (sceImeDialogInit(&param) >= 0) {
        s_imeActive = 1;
        stdControl_bKeyboardBeingShown = 1;
    }
}

void stdControl_VitaForceShowKeyboardWithText(const char16_t* initText)
{
    s_imeDismissedForFocus = 0;
    vita_open_ime_internal(initText);
}

void stdControl_VitaForceShowKeyboard(void)
{
    s_imeDismissedForFocus = 0;
    vita_open_ime_internal(NULL);
}

void stdControl_ShowSystemKeyboard()
{
    // On Vita, OSK is opened explicitly via Cross or Triangle on a focused textbox
    // (stdControl_VitaForceShowKeyboard) to prevent infinite auto-reopen loops.
}

void stdControl_HideSystemKeyboard()
{
    s_imeDismissedForFocus = 0;
    if (s_imeActive) {
        sceImeDialogAbort();
    }
}

void stdControl_VitaUpdateIme(void)
{
    if (!s_imeActive)
        return;

    SceCommonDialogStatus status = sceImeDialogGetStatus();
    if (status == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult result;
        memset(&result, 0, sizeof(result));
        sceImeDialogGetResult(&result);
        sceImeDialogTerm();

        s_imeActive = 0;
        stdControl_bKeyboardBeingShown = 0;
        // Stay closed until focus leaves the textbox or user presses Triangle
        s_imeDismissedForFocus = 1;

        if (result.button == SCE_IME_DIALOG_BUTTON_ENTER) {
            Window_msg_main_handler(g_hWnd, WM_KEYFIRST, VK_END, 0);
            for (int k = 0; k < 32; k++) {
                Window_msg_main_handler(g_hWnd, WM_KEYFIRST, VK_BACK, 0);
                Window_msg_main_handler(g_hWnd, WM_CHAR, VK_BACK, 0);
            }
            for (int i = 0; i < 64 && s_imeInputBuf[i]; i++) {
                uint16_t ch = s_imeInputBuf[i];
                if (ch >= 32 && ch < 127) {
                    Window_msg_main_handler(g_hWnd, WM_CHAR, ch, 0);
                }
            }
        }
    } else if (status == SCE_COMMON_DIALOG_STATUS_NONE) {
        s_imeActive = 0;
        stdControl_bKeyboardBeingShown = 0;
        s_imeDismissedForFocus = 1;
    }
}

static inline int vita_apply_deadzone(int raw, int dz)
{
    int v = raw - 128;
    if (v > -dz && v < dz)
        return 0;
    if (v > 0)
        return ((v - dz) * 127) / (127 - dz);
    return ((v + dz) * 128) / (128 - dz);
}

void stdControl_ReadControls()
{
    flex_d_t khz;

    if (!stdControl_bControlsActive)
        return;

    // Expose PS Vita as a full 4-axis, 18-button twin-stick controller matching
    // sithControl_MapDefaultsJoystick() in src/Devices/sithControl.c:
    //   AXIS_JOY1_X = Strafe, AXIS_JOY1_Y = Forward/Back
    //   AXIS_JOY1_Z = Turn,   AXIS_JOY1_R = Pitch
    //   B17 = Fire1 (R), B16 = Fire2 (L), B4 = Jump (Cross), B2 = Crouch (Circle),
    //   B3 = Activate (Square), B11 = Next Weapon (Triangle), B1 = Use Selected (Select)
    stdControl_bReadJoysticks = 1;
    stdControl_bReadMouse = 1;
    stdControl_aJoystickExists[0] = 1;
    stdControl_aJoystickEnabled[0] = 1;
    stdControl_aAxisEnabled[0] = 1;
    // Mark analog & mouse-look axes active (bit 2 required by stdControl_ReadAxis/Raw!)
    stdControl_aAxes[AXIS_JOY1_X].flags |= 2;
    stdControl_aAxes[AXIS_JOY1_Y].flags |= 2;
    stdControl_aAxes[AXIS_JOY1_Z].flags |= 2;
    stdControl_aAxes[AXIS_JOY1_R].flags |= 2;
    stdControl_aAxes[AXIS_MOUSE_X].flags |= 2;
    stdControl_aAxes[AXIS_MOUSE_Y].flags |= 2;
    sithWeapon_controlOptions &= ~(1 << 5); // Enable joystick

    stdControl_bControlsIdle = 1;
    _memset(stdControl_aKeyIdleTimes, 0, sizeof(int) * JK_NUM_KEYS);
    _memset(stdControl_aKeyPressed, 0, sizeof(int) * JK_NUM_KEYS);
    _memset(stdControl_aAxisStates, 0, sizeof(int) * JK_NUM_AXES);
    stdControl_curReadTime = stdPlatform_GetTimeMsec();
    stdControl_readDeltaTime = stdControl_curReadTime - stdControl_lastReadTime;
    khz = (stdControl_readDeltaTime != 0) ? (1.0 / (flex_d_t)stdControl_readDeltaTime) : (flex_d_t)1.0;
    stdControl_updateKHz = khz;
    stdControl_updateHz = khz * 1000.0;

    static uint32_t s_prevGameplayBtns = 0;
    static int s_selectComboUsed = 0;

    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0) {
        uint32_t b = pad.buttons;
        uint32_t pressed = b & ~s_prevGameplayBtns;
        s_prevGameplayBtns = b;

        // Exact mapping for sithControl_MapDefaultsJoystick():
        // In menus (!jkGame_isDDraw), Cross acts as KEY_JOY1_B1 (Confirm/Select) for jkGuiRend_UpdateController().
        // In gameplay (jkGame_isDDraw), Cross = Jump (B4), Select = Use Selected Force/Inv (B1),
        // and Select + {R, L, Circle, Triangle} = {QuickSave, QuickLoad, Camera Toggle, Prev Weapon}.
        int selHeld = (jkGame_isDDraw && (b & SCE_CTRL_SELECT)) ? 1 : 0;
        if (!selHeld) {
            s_selectComboUsed = 0;
        }
        int comboQuickSave  = selHeld && (b & SCE_CTRL_RTRIGGER);
        int comboQuickLoad  = selHeld && (pressed & SCE_CTRL_LTRIGGER);
        int comboCamera     = selHeld && (b & SCE_CTRL_CIRCLE);
        int comboPrevWeapon = selHeld && (b & SCE_CTRL_TRIANGLE);
        if (comboQuickSave || comboQuickLoad || comboCamera || comboPrevWeapon) {
            s_selectComboUsed = 1;
        }

        if (comboQuickLoad) {
            sithGamesave_Restore("_JKAUTO_.JKS", 0, 1);
        }

        stdControl_UpdateKeyState(DIK_F9,       comboQuickSave,  stdControl_curReadTime); // Quick Save
        stdControl_UpdateKeyState(DIK_MINUS,    comboCamera,     stdControl_curReadTime); // Manual 1P/3P Camera Toggle
        stdControl_UpdateKeyState(KEY_JOY1_B10, comboPrevWeapon, stdControl_curReadTime); // Previous Weapon

        stdControl_UpdateKeyState(KEY_JOY1_B17, !selHeld && !!(b & SCE_CTRL_RTRIGGER), stdControl_curReadTime); // Primary Fire
        stdControl_UpdateKeyState(KEY_JOY1_B16, !selHeld && !!(b & SCE_CTRL_LTRIGGER), stdControl_curReadTime); // Secondary Fire
        if (!jkGame_isDDraw) {
            stdControl_UpdateKeyState(KEY_JOY1_B1, !!(b & SCE_CTRL_CROSS), stdControl_curReadTime); // Menu Confirm
            stdControl_UpdateKeyState(KEY_JOY1_B4, 0, stdControl_curReadTime);
        } else {
            stdControl_UpdateKeyState(KEY_JOY1_B4, !!(b & SCE_CTRL_CROSS), stdControl_curReadTime); // Jump
            // Fire Use Selected Force/Inv only on plain Select (when not used as a combo modifier)
            stdControl_UpdateKeyState(KEY_JOY1_B1, selHeld && !s_selectComboUsed, stdControl_curReadTime);
        }
        stdControl_UpdateKeyState(KEY_JOY1_B2,  !selHeld && !!(b & SCE_CTRL_CIRCLE),   stdControl_curReadTime); // Crouch
        stdControl_UpdateKeyState(KEY_JOY1_B3,  !!(b & SCE_CTRL_SQUARE),               stdControl_curReadTime); // Activate / Use
        stdControl_UpdateKeyState(KEY_JOY1_B11, !selHeld && !!(b & SCE_CTRL_TRIANGLE), stdControl_curReadTime); // Next Weapon

        // D-pad: Inventory (Up/Down) & Force Powers (Left/Right)
        stdControl_UpdateKeyState(KEY_JOY1_HUP,    !!(b & SCE_CTRL_UP),    stdControl_curReadTime);
        stdControl_UpdateKeyState(KEY_JOY1_HDOWN,  !!(b & SCE_CTRL_DOWN),  stdControl_curReadTime);
        stdControl_UpdateKeyState(KEY_JOY1_HLEFT,  !!(b & SCE_CTRL_LEFT),  stdControl_curReadTime);
        stdControl_UpdateKeyState(KEY_JOY1_HRIGHT, !!(b & SCE_CTRL_RIGHT), stdControl_curReadTime);

        // Left stick -> Move/Strafe (AXIS_JOY1_X/Y)
        // Right stick -> Camera Look/Pitch via AXIS_MOUSE_X/Y in gameplay (works on ALL profiles!)
        int lx = vita_apply_deadzone(pad.lx, 18);
        int ly = vita_apply_deadzone(pad.ly, 18);
        int rx = vita_apply_deadzone(pad.rx, 18);
        int ry = vita_apply_deadzone(pad.ry, 18);

        stdControl_aAxisStates[AXIS_JOY1_X] = (lx * 0x7FFF) / 128;
        stdControl_aAxisStates[AXIS_JOY1_Y] = (ly * 0x7FFF) / 128;

        if (jkGame_isDDraw) {
            // Keep JOY1_Z/R zero in gameplay so profiles with both joystick & mouse look don't double-turn
            stdControl_aAxisStates[AXIS_JOY1_Z] = 0;
            stdControl_aAxisStates[AXIS_JOY1_R] = 0;
            if (rx || ry) {
                float nx = (float)rx / 128.0f;
                float ny = (float)ry / 128.0f;
                float ax = (nx < 0.0f) ? -nx : nx;
                float ay = (ny < 0.0f) ? -ny : ny;
                Window_lastXRel += (int)(nx * (0.35f + 0.65f * ax) * 28.0f);
                Window_lastYRel += (int)(ny * (0.35f + 0.65f * ay) * 20.0f);
            }
        } else {
            // In menus, only D-Pad & Left Stick navigate focus (ignore right stick to prevent stick-drift jumps)
            stdControl_aAxisStates[AXIS_JOY1_Z] = 0;
            stdControl_aAxisStates[AXIS_JOY1_R] = 0;
        }

        if (lx || ly || rx || ry || b) {
            stdControl_bControlsIdle = 0;
        }
    }

    stdControl_ReadMouse();
    stdControl_lastReadTime = stdControl_curReadTime;
}

void stdControl_ReadMouse()
{
    if (!stdControl_bReadMouse)
        return;

    stdControl_aAxisStates[AXIS_MOUSE_X] = Window_lastXRel;
    stdControl_aAxisStates[AXIS_MOUSE_Y] = Window_lastYRel;
    stdControl_aAxisStates[AXIS_MOUSE_Z] = Window_mouseWheelY;

    if (Window_lastXRel || Window_lastYRel || Window_mouseWheelY)
        stdControl_bControlsIdle = 0;

    stdControl_dwLastMouseX = stdControl_aAxisStates[AXIS_MOUSE_X];
    stdControl_dwLastMouseY = stdControl_aAxisStates[AXIS_MOUSE_Y];

    Window_lastXRel = 0;
    Window_lastYRel = 0;
    Window_mouseWheelX = 0;
    Window_mouseWheelY = 0;

    stdControl_UpdateKeyState(KEY_MOUSE_B1, Window_bMouseLeft,  stdControl_curReadTime);
    stdControl_UpdateKeyState(KEY_MOUSE_B2, Window_bMouseRight, stdControl_curReadTime);
}

BOOL stdControl_IsSystemKeyboardShowing()
{
    return stdControl_bKeyboardBeingShown;
}
