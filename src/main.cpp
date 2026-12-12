#include "Plugin.h"

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(
    const F4SE::QueryInterface* a_f4se,
    F4SE::PluginInfo* a_info)
{
    if (!a_f4se || !a_info || a_f4se->IsEditor()) {
        return false;
    }

    a_info->infoVersion = F4SE::PluginInfo::kVersion;
    a_info->name = "REW Universal Weapon Skin Randomizer";
    a_info->version = (3u << 24) | (3u << 16) | (3u << 4);
    return true;
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
    return Plugin::Initialize(a_f4se);
}
