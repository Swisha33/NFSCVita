#include <winapi/advapi32.h>
#include <cstring>
#include <lib/registry.h>
#include <platform/log.h>
#include <winapi/support.h>
#include <x86.h>

namespace win32 { namespace advapi32
{

static const LSTATUS ERROR_SUCCESS = 0;
static const LSTATUS ERROR_FILE_NOT_FOUND = 2;
static const LSTATUS ERROR_INVALID_HANDLE = 6;
static const DWORD REG_CREATED_NEW_KEY = 1;
static const DWORD REG_OPENED_EXISTING_KEY = 2;

// The key of a handle: a predefined root or an opened key.
static registry::Key* keyOf(WinApplication* app, HKEY hKey)
{
    if (registry::Key* root = registry::root(hKey))
        return root;
    RegistryKey* key = dynamic_cast<RegistryKey*>(app->getResource(hKey));
    return key ? key->key() : nullptr;
}

static LSTATUS open(WinApplication* app, HKEY hKey, LPCSTR lpSubKey, bool create, PHKEY phkResult,
                    LPDWORD lpdwDisposition)
{
    registry::Key* parent = keyOf(app, hKey);
    if (!parent || !phkResult)
        return ERROR_INVALID_HANDLE;
    registry::Key* key = registry::find(parent, lpSubKey, false);
    if (lpdwDisposition)
        *lpdwDisposition = key ? REG_OPENED_EXISTING_KEY : REG_CREATED_NEW_KEY;
    if (!key && create)
        key = registry::find(parent, lpSubKey, true);
    if (!key)
        return ERROR_FILE_NOT_FOUND;
    *phkResult = app->allocateResource(new RegistryKey(key));
    return ERROR_SUCCESS;
}

LSTATUS RegCloseKey(WinApplication* app, x86::CPU& cpu,
                    HKEY hKey)
{
    RC_USE(cpu);
    registry::flush();
    if (registry::root(hKey))
        return ERROR_SUCCESS;
    return dynamic_cast<RegistryKey*>(app->getResource(hKey)) && app->freeResource(hKey) ? ERROR_SUCCESS
                                                                                       : ERROR_INVALID_HANDLE;
}

LSTATUS RegCreateKeyExA(WinApplication* app, x86::CPU& cpu,
                        HKEY hKey, LPCSTR lpSubKey, DWORD Reserved, LPSTR lpClass, DWORD dwOptions,
                        REGSAM samDesired, LPSECURITY_ATTRIBUTES lpSecurityAttributes, PHKEY phkResult,
                        LPDWORD lpdwDisposition)
{
    RC_USE(cpu);
    RC_USE(Reserved);
    RC_USE(lpClass);
    RC_USE(dwOptions);
    RC_USE(samDesired);
    RC_USE(lpSecurityAttributes);
    return open(app, hKey, lpSubKey, true, phkResult, lpdwDisposition);
}

LSTATUS RegFlushKey(WinApplication* app, x86::CPU& cpu,
                    HKEY hKey)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(hKey);
    registry::flush();
    return ERROR_SUCCESS;
}

LSTATUS RegOpenKeyExA(WinApplication* app, x86::CPU& cpu,
                      HKEY hKey, LPCSTR lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult)
{
    RC_USE(cpu);
    RC_USE(ulOptions);
    RC_USE(samDesired);
    return open(app, hKey, lpSubKey, false, phkResult, nullptr);
}

// The Windows 3.1 form: opens (never creates) with full access.
LSTATUS RegOpenKeyA(WinApplication* app, x86::CPU& cpu,
                    HKEY hKey, LPCSTR lpSubKey, PHKEY phkResult)
{
    RC_USE(cpu);
    return open(app, hKey, lpSubKey, false, phkResult, nullptr);
}

// A null name is the key's default value.
LSTATUS RegQueryValueExA(WinApplication* app, x86::CPU& cpu,
                         HKEY hKey, LPCSTR lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData)
{
    RC_USE(cpu);
    RC_USE(lpReserved);
    registry::Key* key = keyOf(app, hKey);
    if (!key)
    {
        pf::logInfo("RegQueryValueExA(0x%08x, %s): invalid key", unsigned(hKey), lpValueName ? lpValueName : "");
        return ERROR_INVALID_HANDLE;
    }
    const LSTATUS result = LSTATUS(registry::query(key, lpValueName ? lpValueName : "", lpType, lpData, lpcbData));
    if (result == ERROR_FILE_NOT_FOUND)
        pf::logInfo("RegQueryValueExA: no value %s", lpValueName ? lpValueName : "(default)");
    else if (lpValueName && !strcmp(lpValueName, "FirstTime"))
        pf::logInfo("RegQueryValueExA: FirstTime -> %u, data %u (from 0x%08x)", unsigned(result),
                    lpData ? unsigned(lpData[0]) : 0u, callerAddress(app, cpu));
    return result;
}

LSTATUS RegSetValueExA(WinApplication* app, x86::CPU& cpu,
                       HKEY hKey, LPCSTR lpValueName, DWORD Reserved, DWORD dwType, const BYTE* lpData,
                       DWORD cbData)
{
    registry::Key* key = keyOf(app, hKey);
    if (!key)
    {
        pf::logInfo("RegSetValueExA(0x%08x, %s): invalid key", unsigned(hKey), lpValueName ? lpValueName : "");
        return ERROR_INVALID_HANDLE;
    }
    // Windows refuses a nonzero Reserved. Carbon's start-up 007346b0 writes "FirstTime" with Reserved 1, so on PC that
    // write fails and FirstTime keeps the 0 the settings save stored; storing it here made every start a first start,
    // which re-applied the detail preset over the player's video settings.
    if (Reserved != 0)
    {
        pf::logInfo("RegSetValueExA: %s refused (Reserved %u)", lpValueName ? lpValueName : "", unsigned(Reserved));
        return 87;  // ERROR_INVALID_PARAMETER
    }
    // The game's video settings (g_*): who writes which value (the Vita preset kept coming back as Medium, run 98).
    if (lpValueName && lpValueName[0] == 'g' && lpValueName[1] == '_' && dwType == 4 && lpData && cbData >= 4)
    {
        static unsigned logged = 0;
        if (logged++ < 64)
        {
            uint32_t v;
            memcpy(&v, lpData, 4);
            pf::logInfo("RegSetValueExA: %s = %u (from 0x%08x)", lpValueName, unsigned(v), callerAddress(app, cpu));
        }
    }
    registry::setValue(key, lpValueName ? lpValueName : "", dwType, lpData, lpData ? cbData : 0);
    return ERROR_SUCCESS;
}

}}
