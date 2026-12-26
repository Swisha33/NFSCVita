#include <lib/registry.h>
#include <lib/file.h>
#include <lib/guest.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <cstdio>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <cstring>
#include <memory>
#include <strings.h>

namespace win32 { namespace registry
{

struct Value
{
    std::string             name;
    x86::reg32              type;
    std::vector<x86::reg8>  data;
};

struct Key
{
    std::string                         name;
    Key*                                parent;
    std::vector<std::unique_ptr<Key>>   children;
    std::vector<Value>                  values;
};

namespace
{

const x86::reg32 ERROR_SUCCESS = 0;
const x86::reg32 ERROR_FILE_NOT_FOUND = 2;
const x86::reg32 ERROR_MORE_DATA = 234;

struct Root
{
    x86::reg32  handle;
    const char* name;
};

const Root s_rootNames[] =
{
    { HKEY_CLASSES_ROOT,   "HKEY_CLASSES_ROOT" },
    { HKEY_CURRENT_USER,   "HKEY_CURRENT_USER" },
    { HKEY_LOCAL_MACHINE,  "HKEY_LOCAL_MACHINE" },
    { HKEY_USERS,          "HKEY_USERS" },
    { HKEY_CURRENT_CONFIG, "HKEY_CURRENT_CONFIG" },
};
const size_t s_rootCount = sizeof(s_rootNames) / sizeof(s_rootNames[0]);

Key s_roots[s_rootCount];
pf::LwMutex s_mutex("registry", true);
std::string s_path;

Key* child(Key* parent, const std::string& name, bool create)
{
    for (const std::unique_ptr<Key>& k : parent->children)
    {
        if (strcasecmp(k->name.c_str(), name.c_str()) == 0)
            return k.get();
    }
    if (!create)
        return nullptr;
    parent->children.emplace_back(new Key{name, parent, {}, {}});
    return parent->children.back().get();
}

Value* findValue(Key* key, const std::string& name)
{
    for (Value& v : key->values)
    {
        if (strcasecmp(v.name.c_str(), name.c_str()) == 0)
            return &v;
    }
    return nullptr;
}

std::string pathOf(const Key* key)
{
    std::string path;
    for (; key->parent; key = key->parent)
        path = "\\" + key->name + path;
    return key->name + path;
}

// One section per key with values: "[path]", then "name<TAB>type<TAB>hex bytes" lines.
void writeKey(std::string& out, const Key* key)
{
    if (!key->values.empty())
    {
        out += "[" + pathOf(key) + "]\n";
        char hex[3];
        for (const Value& v : key->values)
        {
            char head[32];
            snprintf(head, sizeof(head), "\t%u\t", unsigned(v.type));
            out += v.name;
            out += head;
            for (x86::reg8 b : v.data)
            {
                snprintf(hex, sizeof(hex), "%02x", b);
                out += hex;
            }
            out += '\n';
        }
    }
    for (const std::unique_ptr<Key>& k : key->children)
        writeKey(out, k.get());
}

// Written with sceIo, not newlib's fopen: fopen("w") failed in races (20 times in a row when Options were left from
// the pause menu, vita_challenge_medium_1219.log), so settings changed in a race were lost. A failed write logs the
// SCE error code once per run of failures; the next save writes the whole tree again.
unsigned s_failedSaves = 0;
bool s_dirty = false;           // values changed since the last save (setValue)
SceUInt64 s_dirtySince = 0;

void save()
{
    if (s_path.empty())
        return;
    std::string out;
    for (const Key& root : s_roots)
        writeKey(out, &root);
    // Written beside the file and renamed over it: truncating the file itself left it empty when a write failed or
    // the console lost power in between (the game then started with default options). An interrupted save leaves
    // the old file, or only the new one under its .tmp name, which loadFile() takes when the file is missing or
    // empty. When the rename fails the file is written in place as before.
    const std::string fresh = s_path + ".tmp";
    SceUID fd = -1;
    int written = -1;
    for (int pass = 0; pass < 2; ++pass)
    {
        const std::string& target = pass == 0 ? fresh : s_path;
        // Too many open files (0x80010018, as the NFSCVitaRus fork found for movies): close an idle game file and
        // retry.
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            fd = sceIoOpen(target.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (fd >= 0 || unsigned(fd) != 0x80010018u || !File::parkIdle())
                break;
        }
        written = fd;
        if (fd >= 0)
        {
            written = sceIoWrite(fd, out.data(), out.size());
            sceIoClose(fd);
        }
        if (pass == 1)
            break;
        if (fd < 0 || written != int(out.size()))
        {
            sceIoRemove(fresh.c_str());
            break;      // reported below; the file itself is untouched
        }
        sceIoRemove(s_path.c_str());
        const int renamed = sceIoRename(fresh.c_str(), s_path.c_str());
        if (renamed >= 0)
            break;
        static bool s_renameLogged = false;
        if (!s_renameLogged)
            pf::logError("registry: renaming %s over %s: 0x%08x, written in place instead", fresh.c_str(),
                         s_path.c_str(), unsigned(renamed));
        s_renameLogged = true;
    }
    if (fd < 0 || written != int(out.size()))
    {
        if (s_failedSaves++ == 0)
            pf::logError("registry: cannot write %s (%s 0x%08x, %u bytes)", s_path.c_str(),
                         fd < 0 ? "open" : "write", unsigned(written), unsigned(out.size()));
        return;
    }
    static unsigned s_saves = 0;
    if (++s_saves == 1 || s_saves % 20 == 0)
        pf::logInfo("registry: save %u written (%u bytes)", s_saves, unsigned(out.size()));
    if (s_failedSaves)
    {
        pf::logInfo("registry: %s written again after %u failed saves", s_path.c_str(), s_failedSaves);
        s_failedSaves = 0;
    }
}

void store(Key* key, const std::string& name, x86::reg32 type, const void* data, x86::reg32 size)
{
    Value* v = findValue(key, name);
    if (!v)
    {
        key->values.push_back(Value{name, type, {}});
        v = &key->values.back();
    }
    v->type = type;
    const x86::reg8* bytes = static_cast<const x86::reg8*>(data);
    v->data.assign(bytes, bytes + size);
}

}

static void loadFile(const char* path);

// Values a retail install provides that the game reads; the file's own values win. Not seeded on purpose: "CD Drive"
// (a failed open would then retry on a CD and run the insert-disc loop), the cache sizes and StreamingInstall, whose
// defaults the game handles. ~MHz matches the 500 MHz time stamp counter, so the EA library does not measure the
// clock with a one-second busy wait.
// NFS Carbon (NFSC.exe 007346b0) reads HKLM\Software\Electronic Arts\Electronic Arts\Need for Speed Carbon. Its
// language names (table 0x00a65588): English US, English UK, French, German, Italian, Spanish, Spanish (Mexican).
// Install Dir is the data folder (C:\): without it the game looks for its files under C:\Program Files\EA GAMES.
static void seedDefaults()
{
    static const char language[] = "English US";
    static const char installDir[] = "C:\\";
    Key* carbon = find(root(HKEY_LOCAL_MACHINE), "Software\\Electronic Arts\\Electronic Arts\\Need for Speed Carbon",
                       true);
    setDefault(carbon, "Language", REG_SZ, language, sizeof(language));
    setDefault(carbon, "Install Dir", REG_SZ, installDir, sizeof(installDir));
    const x86::reg32 mhz = x86::TimestampMhz;
    Key* cpu = find(root(HKEY_LOCAL_MACHINE), "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", true);
    setDefault(cpu, "~MHz", REG_DWORD, &mhz, sizeof(mhz));
}

void load(const char* path)
{
    loadFile(path);
    seedDefaults();
}

static void loadFile(const char* path)
{
    pf::LwLockGuard guard(s_mutex);
    for (size_t i = 0; i < s_rootCount; ++i)
    {
        s_roots[i].name = s_rootNames[i].name;
        s_roots[i].parent = nullptr;
    }
    s_path = path;
    FILE* file = fopen(path, "r");
    if (file)
    {
        const int first = fgetc(file);
        if (first == EOF)
        {
            fclose(file);
            file = nullptr;
        }
        else
            ungetc(first, file);
    }
    if (!file)
    {
        // A save interrupted between removing the old file and renaming the new one (save()).
        file = fopen((s_path + ".tmp").c_str(), "r");
        if (file)
            pf::logInfo("registry: %s missing or empty, read from its .tmp copy", path);
    }
    if (!file)
        return;
    Key* key = nullptr;
    char line[4096];
    while (fgets(line, sizeof(line), file))
    {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[')
        {
            char* end = strchr(line, ']');
            if (end)
                *end = 0;
            char* rest = strchr(line + 1, '\\');
            if (rest)
                *rest++ = 0;
            key = nullptr;
            for (size_t i = 0; i < s_rootCount; ++i)
            {
                if (strcmp(s_rootNames[i].name, line + 1) == 0)
                    key = find(&s_roots[i], rest ? rest : "", true);
            }
            continue;
        }
        char* type = strchr(line, '\t');
        char* hex = type ? strchr(type + 1, '\t') : nullptr;
        if (!key || !hex)
            continue;
        *type++ = 0;
        *hex++ = 0;
        std::vector<x86::reg8> data;
        for (size_t i = 0; hex[i] && hex[i + 1]; i += 2)
        {
            const char pair[3] = { hex[i], hex[i + 1], 0 };
            data.push_back(x86::reg8(strtoul(pair, nullptr, 16)));
        }
        store(key, line, x86::reg32(strtoul(type, nullptr, 10)), data.data(), x86::reg32(data.size()));
    }
    fclose(file);
    pf::logInfo("registry: loaded %s", path);
}

Key* root(x86::reg32 handle)
{
    for (size_t i = 0; i < s_rootCount; ++i)
    {
        if (s_rootNames[i].handle == handle)
            return &s_roots[i];
    }
    return nullptr;
}

Key* find(Key* parent, const char* path, bool create)
{
    pf::LwLockGuard guard(s_mutex);
    Key* key = parent;
    while (key && path && *path)
    {
        const char* end = strchr(path, '\\');
        const std::string name = end ? std::string(path, end) : std::string(path);
        if (!name.empty())
            key = child(key, name, create);
        path = end ? end + 1 : nullptr;
    }
    return key;
}

void setValue(Key* key, const std::string& name, x86::reg32 type, const void* data, x86::reg32 size)
{
    pf::LwLockGuard guard(s_mutex);
    // The game writes all its options one value at a time when an options page is left (0x711bef: RegCreateKeyA,
    // about twenty RegSetValueExA, RegCloseKey at 0x711e0f). Writing the file after each value took about 2 s on
    // the memory card (user, 2026-12-26: "loading suspiciously long" on leaving the in-race Audio page), so an
    // unchanged value writes nothing and changed ones are written once, when the key is closed (flush()). A key
    // left open is covered by the one-second limit below.
    if (const Value* had = findValue(key, name))
    {
        if (had->type == type && had->data.size() == size && (size == 0 || memcmp(had->data.data(), data, size) == 0))
            return;
    }
    store(key, name, type, data, size);
    const SceUInt64 now = sceKernelGetProcessTimeWide();
    if (!s_dirty)
    {
        s_dirty = true;
        s_dirtySince = now;
    }
    else if (now - s_dirtySince > 1000000)
    {
        save();
        s_dirty = false;
    }
}

void flush()
{
    pf::LwLockGuard guard(s_mutex);
    if (!s_dirty)
        return;
    save();
    s_dirty = false;
    static unsigned s_flushes = 0;
    if (++s_flushes <= 8)
        pf::logInfo("registry: changed values written at the close of the key (%u)", s_flushes);
}

void setDefault(Key* key, const std::string& name, x86::reg32 type, const void* data, x86::reg32 size)
{
    pf::LwLockGuard guard(s_mutex);
    if (findValue(key, name))
        return;
    store(key, name, type, data, size);
    save();
}

void removeValue(Key* key, const std::string& name)
{
    pf::LwLockGuard guard(s_mutex);
    for (auto it = key->values.begin(); it != key->values.end(); ++it)
    {
        if (strcasecmp(it->name.c_str(), name.c_str()) == 0)
        {
            key->values.erase(it);
            save();
            return;
        }
    }
}

// Without data only the type and size are returned; data that does not fit gives ERROR_MORE_DATA with the size
// needed.
x86::reg32 query(Key* key, const std::string& name, x86::reg32* type, void* data, x86::reg32* size)
{
    pf::LwLockGuard guard(s_mutex);
    const Value* v = findValue(key, name);
    if (!v)
        return ERROR_FILE_NOT_FOUND;
    if (type)
        *type = v->type;
    if (!size)
        return ERROR_SUCCESS;
    const x86::reg32 room = *size;
    *size = x86::reg32(v->data.size());
    if (!data)
        return ERROR_SUCCESS;
    if (room < v->data.size())
        return ERROR_MORE_DATA;
    memcpy(data, v->data.data(), v->data.size());
    return ERROR_SUCCESS;
}

}}
