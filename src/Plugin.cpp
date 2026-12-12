#include "Plugin.h"
#include "../shared/FramePump.h"
#include "SkinRandomizer.h"

namespace
{
    constexpr char kPluginName[] = "REW Universal Weapon Skin Randomizer";

    constexpr std::uint32_t PackVersion(
        std::uint32_t a_major,
        std::uint32_t a_minor,
        std::uint32_t a_patch) noexcept
    {
        return ((a_major & 0xFF) << 24) |
               ((a_minor & 0xFF) << 16) |
               ((a_patch & 0xFFF) << 4);
    }

    constexpr F4SE::PluginVersionData MakeVersionData() noexcept
    {
        F4SE::PluginVersionData data{};
        data.pluginVersion = PackVersion(3, 3, 3);
        for (std::size_t i = 0; i < sizeof(kPluginName) - 1 && i < sizeof(data.name) - 1; ++i) {
            data.name[i] = kPluginName[i];
        }
        data.addressIndependence = F4SE::PluginVersionData::kAddressIndependence_AddressLibrary_1_11_137;
        // This initial build intentionally targets the current AE class-layout family.
        data.structureIndependence = F4SE::PluginVersionData::kStructureIndependence_1_11_137Layout;
        return data;
    }

    bool InitializeLogger()
    {
        const auto logDirectory = logger::log_directory();
        if (!logDirectory) {
            return false;
        }

        const auto logPath = *logDirectory / "REW_UniversalWeaponSkinRandomizer.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath.string(), true);
        auto log = std::make_shared<spdlog::logger>("rew-skin-randomizer", std::move(sink));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::warn);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
        return true;
    }

    void F4SEAPI MessageHandler(F4SE::MessagingInterface::Message* a_message)
    {
        if (!a_message) {
            return;
        }
        switch (a_message->type) {
        case F4SE::MessagingInterface::kGameDataReady:
            SkinRandomizer::OnGameDataReady();
            break;
        case F4SE::MessagingInterface::kPreLoadGame:
            SkinRandomizer::OnPreLoadGame();
            break;
        case F4SE::MessagingInterface::kPostLoadGame:
            SkinRandomizer::OnPostLoadGame();
            break;
        case F4SE::MessagingInterface::kNewGame:
            SkinRandomizer::OnNewGame();
            break;
        default:
            break;
        }
    }
}

extern "C" DLLEXPORT constinit F4SE::PluginVersionData F4SEPlugin_Version = MakeVersionData();

bool Plugin::Initialize(const F4SE::LoadInterface* a_f4se)
{
    if (!a_f4se || a_f4se->IsEditor()) {
        return false;
    }

    if (!InitializeLogger()) {
        return false;
    }

    F4SE::Init(a_f4se);
    const auto registrar = FramePump::GetRegistrar(a_f4se);
    if (!registrar) {
        return false;
    }

    const auto serialization = F4SE::GetSerializationInterface();
    if (!SkinRandomizer::RegisterSerialization(serialization)) {
        spdlog::critical("Could not register F4SE serialization callbacks.");
        return false;
    }

    const auto messaging = F4SE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(MessageHandler)) {
        spdlog::critical("Could not register F4SE messaging listener.");
        return false;
    }

    FramePump::Install<SkinRandomizer::Tick>(registrar);
    spdlog::info("REW Universal Weapon Skin Randomizer 3.3.3 loaded; skins are looked up when the game data is ready.");
    return true;
}
