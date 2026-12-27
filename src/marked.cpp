#include "marked.h"

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "tf2_sdk.h"

namespace marked
{
namespace
{
    struct Entry
    {
        unsigned long long key = 0;
        char               name[64] = {};
    };

    std::vector<Entry> g_entries;
    bool g_loaded = false;

    std::wstring MarksPath()
    {
        wchar_t profile[MAX_PATH] = {};
        const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", profile,
                                                  MAX_PATH);
        if (len == 0 || len >= MAX_PATH)
            return std::wstring();
        return std::wstring(profile) + L"\\MifiInj_marks.txt";
    }

    void Load()
    {
        if (g_loaded)
            return;
        g_loaded = true;

        const std::wstring path = MarksPath();
        if (path.empty())
            return;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"r") != 0 || f == nullptr)
            return;

        char line[256];
        while (std::fgets(line, sizeof(line), f) != nullptr)
        {
            char* sep = std::strchr(line, ' ');
            if (sep == nullptr)
                continue;
            *sep = '\0';
            unsigned long long key = 0;
            if (std::sscanf(line, "%llx", &key) != 1 || key == 0)
                continue;

            char* name = sep + 1;
            while (*name == ' ')
                ++name;
            size_t n = std::strlen(name);
            while (n > 0 && (name[n - 1] == '\n' || name[n - 1] == '\r'))
                name[--n] = '\0';

            Entry e;
            e.key = key;
            std::snprintf(e.name, sizeof(e.name), "%s", name);
            g_entries.push_back(e);
        }
        std::fclose(f);
    }

    void Save()
    {
        const std::wstring path = MarksPath();
        if (path.empty())
            return;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"w") != 0 || f == nullptr)
            return;
        std::fprintf(f, "# MifiInj marked players (key name)\n");
        for (const Entry& e : g_entries)
            std::fprintf(f, "%016llx %s\n", e.key, e.name);
        std::fclose(f);
    }

    template <typename T>
    bool ReadField(const void* address, T* out)
    {
        __try
        {
            *out = *reinterpret_cast<const T*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }
} // namespace

unsigned long long KeyFor(unsigned long long xuid, const char* name)
{
    if (xuid != 0)
        return xuid;
    // FNV-1a over the name, with the top bit set to keep it out of the
    // SteamID64 range (real xuids are well below 2^63).
    unsigned long long h = 1469598103934665603ull;
    for (const char* p = name; p != nullptr && *p != '\0'; ++p)
    {
        h ^= static_cast<unsigned char>(*p);
        h *= 1099511628211ull;
    }
    return h | (1ull << 63);
}

bool IsMarked(unsigned long long key)
{
    Load();
    if (key == 0)
        return false;
    for (const Entry& e : g_entries)
        if (e.key == key)
            return true;
    return false;
}

void SetMarked(unsigned long long key, const char* name, bool on)
{
    Load();
    if (key == 0)
        return;

    for (auto it = g_entries.begin(); it != g_entries.end(); ++it)
    {
        if (it->key != key)
            continue;
        if (!on)
            g_entries.erase(it);
        else if (name != nullptr && name[0] != '\0')
            std::snprintf(it->name, sizeof(it->name), "%s", name);
        Save();
        return;
    }
    if (!on)
        return;

    Entry e;
    e.key = key;
    if (name != nullptr)
        std::snprintf(e.name, sizeof(e.name), "%s", name);
    g_entries.push_back(e);
    Save();
}

void CollectRows(std::vector<Row>& out)
{
    out.clear();
    for (int i = 1; i <= 64; ++i)
    {
        void* entity = tf2::GetClientEntity(i);
        if (entity == nullptr)
            continue;

        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(entity);
        int health = 0;
        unsigned char life = 1;
        if (!ReadField(reinterpret_cast<const void*>(
                           base + tf2::netvars::m_iHealth), &health) ||
            !ReadField(reinterpret_cast<const void*>(
                           base + tf2::netvars::m_lifeState), &life))
            continue;
        if (life != 0 || health <= 0)
            continue;

        Row row;
        char name[64] = {};
        unsigned long long xuid = 0;
        if (!tf2::GetPlayerIdentity(i, name, sizeof(name), &xuid) ||
            name[0] == '\0')
            continue;

        int team = 0;
        ReadField(reinterpret_cast<const void*>(
                      base + tf2::netvars::m_iTeamNum), &team);

        row.index = i;
        row.team = team;
        row.cls = tf2::GetEntityClass(entity);
        row.health = health;
        row.key = KeyFor(xuid, name);
        std::snprintf(row.name, sizeof(row.name), "%s", name);
        row.marked = IsMarked(row.key);
        out.push_back(row);
    }
}
} // namespace marked
