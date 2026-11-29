#pragma once

#include <cstdint>

#include <deki/SetupComponent.h>
#include <deki/reflection/Property.h>

#include "TactilityPackage.h"

namespace DekiTactility
{

/// Boot component that gives the game Tactility's LoRa radio as deki-lora's
/// (DekiLora::DekiLoRa::GetCurrent()), with the same API as on Deki's own
/// firmware. Tactility runs the chip, and its mesh (Meshtastic or MeshCore)
/// holds it while it is on: then the game has none (DekiLoRa::GetStatus() is
/// Busy) until the user turns the mesh off, and gives it back when it closes.
/// Does nothing in a project without deki-lora, or on a device without LoRa.
DEKI_CATEGORY("Tactility")
DEKI_DISPLAY_NAME("Tactility LoRa")
DEKI_DESCRIPTION("Uses Tactility's LoRa radio for deki-lora, when the mesh is not using it.")
class DEKI_TACTILITY_API TactilityLoRaSetup : public Deki::SetupComponent
{
public:
    DEKI_EXPORT
    DEKI_TOOLTIP("Carrier frequency in Hz. It must be one your region allows: 868100000 in Europe, 915000000 in "
                 "the Americas. Tactility refuses one outside the region set in its settings.")
    DEKI_RANGE(150000000, 960000000)
    int32_t frequencyHz = 868100000;

    DEKI_EXPORT
    DEKI_TOOLTIP("7 is fastest; each step up doubles the time on air and adds range")
    DEKI_RANGE(7, 12)
    int32_t spreadingFactor = 7;

    DEKI_EXPORT
    DEKI_TOOLTIP("Bandwidth in kHz: 125, 250 or 500 (or 62.5 and below, written as 62, 41, 31, 20, 15, 10, 7)")
    DEKI_RANGE(7, 500)
    int32_t bandwidthKHz = 125;

    DEKI_EXPORT
    DEKI_TOOLTIP("Coding rate 4/5 to 4/8, as 5 to 8: more is sturdier and slower")
    DEKI_RANGE(5, 8)
    int32_t codingRate = 5;

    DEKI_EXPORT
    DEKI_TOOLTIP("Transmit power in dBm. Europe's 868.0-868.6 MHz allows 14.")
    DEKI_RANGE(-9, 22)
    int32_t txPowerDbm = 14;

    DEKI_EXPORT
    DEKI_TOOLTIP("Sync word: radios only hear others with the same one. 0x12 (18) private, 0x34 (52) LoRaWAN.")
    DEKI_RANGE(0, 255)
    int32_t syncWord = 0x12;

    DEKI_EXPORT
    DEKI_TOOLTIP("Most of the time the radio may be sending, in percent: after a packet it waits until that holds. "
                 "Europe's 868.0-868.6 MHz allows 1. 100 turns the limit off, where the law allows it.")
    DEKI_RANGE(0.1, 100)
    float dutyCyclePercent = 1.0f;

    void Setup(SetupCallback onComplete) override;
    const char* GetSetupName() const override { return "Tactility LoRa"; }
};

}  // namespace DekiTactility
