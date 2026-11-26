#pragma once

#include <F4SE/Interfaces.h>

namespace SkinRandomizer
{
    bool RegisterSerialization(const F4SE::SerializationInterface* a_interface);
    void OnGameDataReady();
    void OnPreLoadGame();
    void OnPostLoadGame();
    void OnNewGame();
}
