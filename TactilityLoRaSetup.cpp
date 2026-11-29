#include "TactilityLoRaSetup.h"

#include "TactilityLoRa.h"

namespace DekiTactility
{

#if !defined(DEKI_EDITOR) && defined(DEKI_PACKAGE_TACTILITY)

namespace
{

// The SX1262's bandwidths as Tactility's driver takes them, from the whole
// kHz the Inspector shows (the fractional ones written without decimals).
uint32_t BandwidthHz(int32_t kHz)
{
    switch (kHz)
    {
        case 7: return 7800;
        case 10: return 10400;
        case 15: return 15600;
        case 20: return 20800;
        case 31: return 31250;
        case 41: return 41700;
        case 62: return 62500;
        default: return static_cast<uint32_t>(kHz) * 1000;
    }
}

}  // namespace

void TactilityLoRaSetup::Setup(SetupCallback onComplete)
{
    TactilityLoRaConfig config;
    config.frequencyHz = static_cast<uint32_t>(frequencyHz);
    config.spreadingFactor = spreadingFactor;
    config.bandwidthHz = BandwidthHz(bandwidthKHz);
    config.codingRate = codingRate;
    config.txPowerDbm = txPowerDbm;
    config.syncWord = syncWord;
    config.dutyCyclePercent = dutyCyclePercent;
    // Nothing without deki-lora. The radio is optional: a device without one,
    // or with the mesh on it, still runs the game.
    StartLoRa(config);
    onComplete(true);
}

#else

void TactilityLoRaSetup::Setup(SetupCallback onComplete)
{
    onComplete(true);
}

#endif

}  // namespace DekiTactility
