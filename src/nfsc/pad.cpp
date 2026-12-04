// The Vita pad's default bindings in Carbon: NFSUG2_VITA's layout (its README, "Controls").
//
// Carbon has no layout for our joystick and used its generic PC one (Triangle gas, R pause). The bindings are 72
// rows at 0xa98700 {name, triples*}; triples 0/1 are the keyboard, 2p+2 / 2p+3 controller port p's primary /
// secondary, each {kind, port, control}. Kinds: 2 button, 4/5 axis -/+. 00689550 writes a port's rows 0..46 with
// the game's defaults (device creation, Controls -> Restore Defaults, a full reset). Layout of the table and the row
// meanings from the Mac port (refs/nfs-carbon-mac, mods/core/nfsc/pad.h, MIT).
//
// The UG2 layout is the DEFAULT, not a rule (as in the Mac port): the first time a port's device exists, its rows
// (the game's own defaults) are remembered; on any frame where rows 0, 1, 4, 5, 6 are exactly those again (a fresh
// profile, Restore Defaults, a profile saved before this layout), the port gets the UG2 layout. A remap on the
// Controls screen makes the rows differ, so it is kept and saved as usual.
//
// Our joystick (src/lib/controls.cpp): buttons 0 Triangle, 1 Circle, 2 Cross, 3 Square, 4 / 5 rear touch upper
// left / right, 6 L, 7 R, 8 Select (tap), 9 Start, 10 / 11 rear touch lower left / right, 12-15 d-pad up, right,
// down, left, 16 / 17 front touch left / right half; axes 0 X / 1 Y = left stick, 2 Z / 5 Rz = right stick.
//
// Setting ug2_layout (default on).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <x86.h>

#include <cstring>
#include <string>

namespace nfsc
{

extern bool g_padBackLifted;   // main.cpp's console keyboard: row 38 (Back) is left alone

namespace
{

const x86::reg32 PadTable = 0x00a98704;     // rows, stride 8: triples pointer
const x86::reg32 PadDevices = 0x00a986d0;   // device per port
const x86::reg32 PadPortCount = 0x00a98948;
const unsigned DefaultRows = 47;
const unsigned MaxPorts = 4;

enum : x86::reg32 { Button = 2, AxisMinus = 4, AxisPlus = 5, RotationMinus = 6, RotationPlus = 7 };
enum : x86::reg32
{
    Triangle = 0, Circle = 1, Cross = 2, Square = 3, RearUpperLeft = 4, RearUpperRight = 5, L = 6, R = 7,
    Select = 8, Start = 9, RearLowerLeft = 10, RearLowerRight = 11, DpadUp = 12, DpadRight = 13, DpadDown = 14,
    DpadLeft = 15, FrontLeft = 16, FrontRight = 17
};
const x86::reg32 StickX = 0, StickY = 1;
// The right stick: X on lZ (axis kinds 4/5, control 2) and Y on lRz (rotation kinds 6/7, control 2), as XInput
// pads report it and the Mac port binds rows 33-36 (XtendedInput's Carbon defaults, "menus: right stick").
const x86::reg32 RightStickX = 2, RightStickY = 2;

struct Binding
{
    uint8_t row;
    x86::reg32 kind, control, kind2, control2;
};

// UG2 Vita: R gas, L brake / reverse, left stick steer, Cross handbrake, Circle nitrous, Triangle / Square shift
// up / down (UG2 also shifts on the rear upper corners: left out, the user's choice), Select reset car, Start pause;
// menus: d-pad and left stick move, Cross select, Circle back. Carbon only: Speedbreaker on d-pad down, crew on
// d-pad left (UG2's free-roam d-pad shortcuts have no Carbon rows), engage event on d-pad up. Rows 21/22 ("HUD pad
// left / right" in the Mac port) stay unbound: their use is not known and d-pad left is the crew.
// FE button 0 (prompt SELECT) is Select; the menu triggers (L1 / R1) stay on L / R, which before also were FE
// buttons 0 / 1. The touch zones are not in this table: see the touch settings below.
const Binding Layout[] =
{
    { 0, Button, R, 0, 0 },                             // gas
    { 1, Button, L, 0, 0 },                             // brake / reverse
    { 2, AxisMinus, StickX, 0, 0 },                     // steer left
    { 3, AxisPlus, StickX, 0, 0 },                      // steer right
    { 4, Button, Cross, 0, 0 },                         // handbrake
    { 5, Button, DpadDown, 0, 0 },                      // Speedbreaker
    { 6, Button, Circle, 0, 0 },                        // nitrous
    { 7, Button, Square, 0, 0 },                        // shift down
    { 8, Button, Triangle, 0, 0 },                      // shift up
    { 18, Button, Select, 0, 0 },                       // reset car
    { 19, Button, DpadLeft, 0, 0 },                     // crew
    { 20, Button, DpadUp, 0, 0 },                       // engage event
    { 28, Button, Start, 0, 0 },                        // pause
    { 29, Button, DpadLeft, AxisMinus, StickX },        // menu left
    { 30, Button, DpadRight, AxisPlus, StickX },        // menu right
    { 31, Button, DpadUp, AxisMinus, StickY },          // menu up
    { 32, Button, DpadDown, AxisPlus, StickY },         // menu down
    { 33, AxisMinus, RightStickX, 0, 0 },               // menu right stick left (world map cursor)
    { 34, AxisPlus, RightStickX, 0, 0 },                // menu right stick right
    { 35, RotationMinus, RightStickY, 0, 0 },           // menu right stick up
    { 36, RotationPlus, RightStickY, 0, 0 },            // menu right stick down
    { 37, Button, Cross, 0, 0 },                        // accept
    { 38, Button, Circle, 0, 0 },                       // back
    { 39, Button, Start, 0, 0 },                        // start
    { 40, Button, L, 0, 0 },                            // menu L
    { 41, Button, R, 0, 0 },                            // menu R
    { 42, Button, Select, 0, 0 },                       // FE button 0 (prompt SELECT)
    { 45, Button, Square, 0, 0 },                       // FE button 4
    { 46, Button, Triangle, 0, 0 },                     // FE button 5
};

const unsigned SignatureRows[] = { 0, 1, 4, 5, 6 };

bool s_enabled = true;
bool s_haveDefaults[MaxPorts] = {};
x86::reg32 s_defaults[MaxPorts][DefaultRows][2][3];

x86::reg32 triple(win32::WinApplication* app, unsigned row, unsigned slot)
{
    const x86::reg32 rows = app->getMemory<x86::reg32>(PadTable + row * 8);
    return rows ? rows + slot * 12 : 0;
}

void set(win32::WinApplication* app, unsigned port, unsigned row, unsigned secondary, x86::reg32 kind,
         x86::reg32 control)
{
    const x86::reg32 at = triple(app, row, 2 * port + 2 + secondary);
    if (!at)
        return;
    app->getMemory<x86::reg32>(at) = kind;
    app->getMemory<x86::reg32>(at + 4) = kind ? port : 0;
    app->getMemory<x86::reg32>(at + 8) = kind ? control : 0;
}

void apply(win32::WinApplication* app, unsigned port)
{
    for (unsigned row = 0; row < DefaultRows; ++row)
    {
        set(app, port, row, 0, 0, 0);
        set(app, port, row, 1, 0, 0);
    }
    for (const Binding& b : Layout)
    {
        set(app, port, b.row, 0, b.kind, b.control);
        set(app, port, b.row, 1, b.kind2, b.control2);
    }
}

bool snapshot(win32::WinApplication* app, unsigned port, x86::reg32 (&out)[DefaultRows][2][3])
{
    for (unsigned row = 0; row < DefaultRows; ++row)
        for (unsigned s = 0; s < 2; ++s)
        {
            const x86::reg32 at = triple(app, row, 2 * port + 2 + s);
            if (!at)
                return false;
            for (unsigned k = 0; k < 3; ++k)
                out[row][s][k] = app->getMemory<x86::reg32>(at + 4 * k);
        }
    return true;
}

// Rows 0 1 4 5 6 (kind and control of both slots) as the game's defaults put them.
bool isDefault(win32::WinApplication* app, unsigned port)
{
    for (unsigned row : SignatureRows)
        for (unsigned s = 0; s < 2; ++s)
        {
            const x86::reg32 at = triple(app, row, 2 * port + 2 + s);
            if (!at || app->getMemory<x86::reg32>(at) != s_defaults[port][row][s][0]
                || app->getMemory<x86::reg32>(at + 8) != s_defaults[port][row][s][2])
                return false;
        }
    return true;
}

// The first version of this layout (2026-11-18) also shifted on the rear upper corners (rows 7 / 8 secondary); a
// profile saved with it gets them removed, as long as both are still exactly so.
void dropRearShift(win32::WinApplication* app, unsigned port)
{
    const x86::reg32 down = triple(app, 7, 2 * port + 3), up = triple(app, 8, 2 * port + 3);
    if (!down || !up || app->getMemory<x86::reg32>(down) != Button || app->getMemory<x86::reg32>(up) != Button
        || app->getMemory<x86::reg32>(down + 8) != RearUpperLeft || app->getMemory<x86::reg32>(up + 8) != RearUpperRight)
        return;
    set(app, port, 7, 1, 0, 0);
    set(app, port, 8, 1, 0, 0);
    pf::logInfo("pad: controller %u: rear-touch shifting removed", port);
}

// Rows 33-36 (the right stick in menus: the world map cursor) came with the layout on 2026-11-23; a profile saved
// before has them unbound and gets them, as long as all four are still unbound.
void addRightStick(win32::WinApplication* app, unsigned port)
{
    for (unsigned row = 33; row <= 36; ++row)
    {
        const x86::reg32 at = triple(app, row, 2 * port + 2);
        if (!at || app->getMemory<x86::reg32>(at) != 0)
            return;
    }
    for (const Binding& b : Layout)
        if (b.row >= 33 && b.row <= 36)
            set(app, port, b.row, 0, b.kind, b.control);
    pf::logInfo("pad: controller %u: right stick added for the menus (world map cursor)", port);
}

// Every Vita input has a setting for driving and one for menus (the user, 2026-12-04): the buttons (btn_*), the
// front screen's halves (touch_front_left / right; in menus the screen is the cursor, touch_front_menu) and the rear
// panel's corners (touch_rear_*). Defaults are the layout above; touch defaults: front left / right look back /
// camera (UG2 had them on the rear lower corners), rear upper corners FE button 1 (prompts L2 / R2), rear lower
// corners FE button 3 (L3 / R3, the only stick click Carbon's menus use: the Mac port's row 44), nothing while
// driving. The settings own their inputs: at every Present an input is taken out of every row of rows 0..46 it was
// not chosen for, then put into its chosen rows (the primary slot when free, else the secondary), so a profile's
// saved layout follows. Setting button_layout=game leaves the buttons to the game's Controls screen (as before:
// the layout above for a fresh profile, remaps kept); the touch zones are owned either way.
struct Action
{
    const char* name;
    int row;
};

const Action DriveActions[] =
{
    { "none", -1 }, { "gas", 0 }, { "brake", 1 }, { "steer_left", 2 }, { "steer_right", 3 }, { "handbrake", 4 },
    { "speedbreaker", 5 }, { "nitrous", 6 }, { "shift_down", 7 }, { "shift_up", 8 }, { "reset_car", 18 },
    { "crew", 19 }, { "engage_event", 20 }, { "camera", 24 }, { "look_back", 25 }, { "pause", 28 },
};
const Action MenuActions[] =
{
    { "none", -1 }, { "move_left", 29 }, { "move_right", 30 }, { "move_up", 31 }, { "move_down", 32 },
    { "accept", 37 }, { "back", 38 }, { "start", 39 }, { "menu_l", 40 }, { "menu_r", 41 }, { "select", 42 },
    { "l2_r2", 43 }, { "l3_r3", 44 }, { "square", 45 }, { "triangle", 46 },
};

struct Zone
{
    x86::reg32 button;
    bool touch;
    const char* driveKey;
    const char* driveDefault;
    const char* menuKey;        // nullptr: the front screen is the menu cursor (gamepad.cpp)
    const char* menuDefault;
};

const Zone Zones[] =
{
    { Cross, false, "btn_cross", "handbrake", "btn_cross_menu", "accept" },
    { Circle, false, "btn_circle", "nitrous", "btn_circle_menu", "back" },
    { Square, false, "btn_square", "shift_down", "btn_square_menu", "square" },
    { Triangle, false, "btn_triangle", "shift_up", "btn_triangle_menu", "triangle" },
    { L, false, "btn_l", "brake", "btn_l_menu", "menu_l" },
    { R, false, "btn_r", "gas", "btn_r_menu", "menu_r" },
    { Select, false, "btn_select", "reset_car", "btn_select_menu", "select" },
    { Start, false, "btn_start", "pause", "btn_start_menu", "start" },
    { DpadUp, false, "btn_up", "engage_event", "btn_up_menu", "move_up" },
    { DpadDown, false, "btn_down", "speedbreaker", "btn_down_menu", "move_down" },
    { DpadLeft, false, "btn_left", "crew", "btn_left_menu", "move_left" },
    { DpadRight, false, "btn_right", "none", "btn_right_menu", "move_right" },
    { FrontLeft, true, "touch_front_left", "look_back", nullptr, nullptr },
    { FrontRight, true, "touch_front_right", "camera", nullptr, nullptr },
    { RearUpperLeft, true, "touch_rear_ul", "none", "touch_rear_ul_menu", "l2_r2" },
    { RearUpperRight, true, "touch_rear_ur", "none", "touch_rear_ur_menu", "l2_r2" },
    { RearLowerLeft, true, "touch_rear_ll", "none", "touch_rear_ll_menu", "l3_r3" },
    { RearLowerRight, true, "touch_rear_lr", "none", "touch_rear_lr_menu", "l3_r3" },
};
const unsigned ZoneCount = sizeof(Zones) / sizeof(Zones[0]);
int s_zoneRows[ZoneCount][2];   // driving row, menu row (-1 none)
bool s_ownButtons = true;       // button_layout=settings

template <size_t N>
int actionRow(const Action (&actions)[N], const char* key, const char* fallback)
{
    const char* value = pf::Config::getString(key, fallback);
    for (const Action& a : actions)
        if (strcmp(a.name, value) == 0)
            return a.row;
    pf::logError("pad: %s=%s is not an action for it, %s used", key, value, fallback);
    for (const Action& a : actions)
        if (strcmp(a.name, fallback) == 0)
            return a.row;
    return -1;
}

void loadZones()
{
    s_ownButtons = std::string(pf::Config::getString("button_layout", "settings")) != "game";
    for (unsigned z = 0; z < ZoneCount; ++z)
    {
        s_zoneRows[z][0] = actionRow(DriveActions, Zones[z].driveKey, Zones[z].driveDefault);
        s_zoneRows[z][1] = Zones[z].menuKey ? actionRow(MenuActions, Zones[z].menuKey, Zones[z].menuDefault) : -1;
    }
    pf::logInfo("pad: buttons %s, touch zones from the settings",
                s_ownButtons ? "from the settings (button_layout=settings)" : "from the game's Controls screen");
}

bool owned(unsigned z)
{
    return Zones[z].touch || s_ownButtons;
}

bool wanted(unsigned z, unsigned row)
{
    return s_zoneRows[z][0] == int(row) || s_zoneRows[z][1] == int(row);
}

bool holds(win32::WinApplication* app, x86::reg32 at, x86::reg32 button)
{
    return at && app->getMemory<x86::reg32>(at) == Button && app->getMemory<x86::reg32>(at + 8) == button;
}

void applyZones(win32::WinApplication* app, unsigned port)
{
    const unsigned BackRow = 38;   // lifted by main.cpp while the console keyboard is open
    // First every owned input out of the rows it was not chosen for (and out of a second slot of a chosen row) ...
    for (unsigned z = 0; z < ZoneCount; ++z)
    {
        if (!owned(z))
            continue;
        for (unsigned row = 0; row < DefaultRows; ++row)
        {
            if (row == BackRow && g_padBackLifted)
                continue;
            bool kept = false;
            for (unsigned slot = 0; slot < 2; ++slot)
            {
                if (!holds(app, triple(app, row, 2 * port + 2 + slot), Zones[z].button))
                    continue;
                if (wanted(z, row) && !kept)
                    kept = true;
                else
                    set(app, port, row, slot, 0, 0);
            }
        }
    }
    // ... then into the chosen rows.
    static unsigned s_reported = 0;
    for (unsigned z = 0; z < ZoneCount; ++z)
    {
        if (!owned(z))
            continue;
        for (int i = 0; i < 2; ++i)
        {
            const int row = s_zoneRows[z][i];
            if (row < 0 || (row == int(BackRow) && g_padBackLifted))
                continue;
            const x86::reg32 primary = triple(app, row, 2 * port + 2), secondary = triple(app, row, 2 * port + 3);
            if (holds(app, primary, Zones[z].button) || holds(app, secondary, Zones[z].button))
                continue;
            if (primary && app->getMemory<x86::reg32>(primary) == 0)
                set(app, port, row, 0, Button, Zones[z].button);
            else if (secondary && app->getMemory<x86::reg32>(secondary) == 0)
                set(app, port, row, 1, Button, Zones[z].button);
            else if (s_reported < 8)
            {
                ++s_reported;
                pf::logError("pad: %s: that action already has two inputs (pad row %d), not added",
                             i ? Zones[z].menuKey : Zones[z].driveKey, row);
            }
        }
    }
}

// FE buttons 0 / 1 were on R / L before 2026-12-04 (FE button 3 unbound): a profile saved with exactly that gets
// Select for FE button 0 and FE button 1 freed for the touch zones.
bool isButton(win32::WinApplication* app, unsigned port, unsigned row, x86::reg32 control)
{
    const x86::reg32 at = triple(app, row, 2 * port + 2);
    return at && app->getMemory<x86::reg32>(at) == Button && app->getMemory<x86::reg32>(at + 8) == control;
}

void moveFeButtons(win32::WinApplication* app, unsigned port)
{
    if (!isButton(app, port, 42, R) || !isButton(app, port, 43, L))
        return;
    set(app, port, 42, 0, Button, Select);
    set(app, port, 43, 0, 0, 0);
    pf::logInfo("pad: controller %u: menu button 0 moved to Select, button 1 to the rear touch panel", port);
}

}

bool g_padBackLifted = false;

void installPad()
{
    s_enabled = pf::Config::getBool("ug2_layout", true);
    loadZones();
}

// Per Present.
void padPresent(win32::WinApplication* app, x86::CPU&)
{
    x86::reg32 ports = app->getMemory<x86::reg32>(PadPortCount);
    if (ports > MaxPorts)
        ports = MaxPorts;
    for (unsigned port = 0; port < ports; ++port)
    {
        if (!app->getMemory<x86::reg32>(PadDevices + port * 4))
            continue;
        if (!s_enabled)
        {
            applyZones(app, port);
            continue;
        }
        if (!s_haveDefaults[port])
        {
            // The first frame with the device: the game's own defaults (a joystick has a gas binding then).
            if (!snapshot(app, port, s_defaults[port]) || s_defaults[port][0][0][0] == 0)
                continue;
            s_haveDefaults[port] = true;
            pf::logInfo("pad: controller %u: game defaults gas {%u %u}, nitrous {%u %u}", port,
                        unsigned(s_defaults[port][0][0][0]), unsigned(s_defaults[port][0][0][2]),
                        unsigned(s_defaults[port][6][0][0]), unsigned(s_defaults[port][6][0][2]));
        }
        if (isDefault(app, port))
        {
            apply(app, port);
            pf::logInfo("pad: controller %u set to the UG2 Vita layout", port);
        }
        else
        {
            dropRearShift(app, port);
            addRightStick(app, port);
            moveFeButtons(app, port);
        }
        applyZones(app, port);
    }
}

}
