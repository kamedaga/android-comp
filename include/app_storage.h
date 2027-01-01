#pragma once
#include "../storage/protocol.h"
#include <cstring>

namespace Capcomp {
inline constexpr char Dex_cache[] = "/dalvik-cache/x86_64/";
inline constexpr char Current_profiles[] = "/misc/profiles/cur/0/";
inline constexpr char const *App_parents[] = {
    "/user/0/", "/user_de/0/", Current_profiles, "/misc/profiles/ref/",
    "/media/0/Android/data/", "/media/0/Android/media/", "/media/0/Android/obb/"
};

// The launcher supplies the package and IDs. Only external directories can
// be provisioned by the app. installd owns creation of the two internal roots.
inline Storage::Scope app_scope(unsigned uid, unsigned gid, unsigned pid, char const *package)
{
    Storage::Scope scope{};
    scope.uid = uid;
    scope.gid = gid;
    scope.pid = pid;
    if (std::strlen(package) >= sizeof(scope.leaf)) return scope;
    std::strcpy(scope.leaf, package);
    std::strcpy(scope.shared_files, Dex_cache);
    scope.shared_uid = 1000; // artd publishes files owned by AID_SYSTEM.
    // Android maps application IDs 10000..19999 to shared GIDs 50000..59999.
    scope.shared_gid = uid >= 10000 && uid < 20000 ? uid - 10000 + 50000 : uid;
    static_assert(sizeof(App_parents) / sizeof(*App_parents) <= sizeof(scope.parents) / sizeof(*scope.parents));
    for (unsigned i = 0; i < sizeof(App_parents) / sizeof(*App_parents); ++i) {
        if (std::strlen(App_parents[i]) >= sizeof(scope.parents[i])) return {};
        std::strcpy(scope.parents[i], App_parents[i]);
        if (!std::strcmp(App_parents[i], Current_profiles)) scope.by_owner |= 1u << i;
        if (!std::strncmp(App_parents[i], "/media/", 7)) scope.provision |= 1u << i;
        if (!std::strcmp(App_parents[i], "/misc/profiles/ref/")) scope.read_only |= 1u << i;
    }
    return scope;
}
}
