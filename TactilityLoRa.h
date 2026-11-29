#pragma once

#include <cstdint>

// Deki's LoRa on Tactility's radio (TactilityLoRa.cpp).

namespace DekiTactility
{

/// The radio settings a game runs with, as TactilityLoRaSetup holds them.
struct TactilityLoRaConfig
{
    uint32_t frequencyHz = 868100000;
    int spreadingFactor = 7;
    uint32_t bandwidthHz = 125000;  // one of the SX1262's: 7800 to 500000
    int codingRate = 5;             // 4/5
    int txPowerDbm = 14;
    int syncWord = 0x12;
    float dutyCyclePercent = 1.0f;
};

/// Starts taking Tactility's LoRa radio for the game, as deki-lora's current
/// radio (DekiLora::DekiLoRa::GetCurrent()). While Tactility's mesh or
/// another app holds it, the game has none (status Busy) and it is tried
/// again each second, so it becomes the game's once the user turns the mesh
/// off. Does nothing in a project without deki-lora.
void StartLoRa(const TactilityLoRaConfig& config);

/// Turns the radio off and gives it back to Tactility, if the game has it.
/// main() calls it once the game has stopped: until it is given back, the
/// mesh cannot use it.
void ShutdownLoRa();

}  // namespace DekiTactility
