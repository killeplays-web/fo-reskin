#pragma once

#include <F4SE/Interfaces.h>

namespace SkinRandomizer
{
    bool RegisterSerialization(const F4SE::SerializationInterface* a_interface);
    void Tick();
    void OnGameDataReady();
    void OnPreLoadGame();
    void OnPostLoadGame();
    void OnNewGame();
}
