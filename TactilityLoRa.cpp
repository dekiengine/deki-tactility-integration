// Deki's LoRa on Tactility's radio.
//
// Tactility owns the LoRa radio: its kernel driver (sx126x-module) runs the
// chip and shares the SPI bus with the display and SD card, and its mesh
// (Meshtastic or MeshCore) holds the radio for as long as it is on. An app
// must not drive the chip itself, as Deki's own firmware does (deki-lora's
// SX1262 driver): that would reset it under the mesh. It takes the radio
// through the kernel's API instead: radio_acquire() claims it (the claim is
// advisory, and is how the mesh and apps share it), the settings and sends go
// through the driver, and received packets come as events.
//
// While someone else holds the radio, the game has none: deki-lora's status
// says Busy, with the holder's name ("mesh"), and the claim is tried again
// each second. The game never turns the mesh off: that is the user's choice.
//
// Packets are deki-lora's own: explicit header, CRC on, an 8-symbol preamble
// and the same sync word encoding, so a Tactility device and one running
// Deki's firmware hear each other on the same settings.

#include "TactilityLoRa.h"

#if defined(DEKI_TACTILITY_TARGET) && !defined(DEKI_EDITOR) && defined(DEKI_PACKAGE_LORA)

#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <string>

#include <deki/Engine.h>
#include <deki/LogSystem.h>

#include "DekiLoRa.h"     // from deki-lora
#include "ILoRaRadio.h"   // from deki-lora
#include "LoRaAirtime.h"  // from deki-lora

extern "C"
{
#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/drivers/radio.h>
#include <tactility/error.h>
}

namespace DekiTactility
{
namespace
{

#ifdef DEKI_TACTILITY_APP_ID
constexpr const char* kOwner = DEKI_TACTILITY_APP_ID;
#else
constexpr const char* kOwner = "deki";
#endif

// What the mesh calls itself when it holds the radio.
constexpr const char* kMeshOwner = "mesh";

constexpr uint32_t kRetryMs = 1000;
// The kernel turns the radio on and off on its own thread.
constexpr uint32_t kSwitchTimeoutMs = 5000;
constexpr int kPreambleLength = 8;  // deki-lora's SX1262 driver's
constexpr size_t kQueueLimit = 8;   // the last 8, as deki-lora keeps

uint32_t NowMs()
{
    using namespace std::chrono;
    return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

const char* ParameterName(RadioParameter parameter)
{
    switch (parameter)
    {
        case RADIO_PARAMETER_FREQUENCY: return "frequency";
        case RADIO_PARAMETER_BANDWIDTH: return "bandwidth";
        case RADIO_PARAMETER_SPREADING_FACTOR: return "spreading factor";
        case RADIO_PARAMETER_CODING_RATE: return "coding rate";
        case RADIO_PARAMETER_SYNC_WORD: return "sync word";
        case RADIO_PARAMETER_PREAMBLE_LENGTH: return "preamble length";
        case RADIO_PARAMETER_POWER: return "power";
        default: return "setting";
    }
}

bool CanDoLoRa(Device* device)
{
    return radio_can_transmit(device, RADIO_MODULATION_LORA) && radio_can_receive(device, RADIO_MODULATION_LORA);
}

// The first radio that sends and receives LoRa, with a reference taken. A
// device may have others (ESP-NOW over Wi-Fi is a radio too).
Device* FindLoRaRadio()
{
    Device* found = nullptr;
    device_for_each_of_type(&RADIO_TYPE, &found,
                            [](Device* device, void* context)
                            {
                                if (!device_is_ready(device) || !CanDoLoRa(device) || device_get(device) != ERROR_NONE)
                                {
                                    return true;
                                }
                                *static_cast<Device**>(context) = device;
                                return false;
                            });
    return found;
}

class TactilityLoRaRadio : public DekiLora::ILoRaRadio
{
public:
    explicit TactilityLoRaRadio(const TactilityLoRaConfig& config) : m_Config(config)
    {
        task_event_group_construct(&m_Group);
    }

    // Once a frame.
    void Update()
    {
        const uint32_t now = NowMs();
        switch (m_Phase)
        {
            case Phase::Waiting:
                if (now - m_LastTryMs >= kRetryMs || !m_Tried)
                {
                    m_LastTryMs = now;
                    m_Tried = true;
                    TryTake();
                }
                break;
            case Phase::TurningOff:
                if (State() == RADIO_STATE_OFF)
                {
                    ConfigureAndTurnOn();
                }
                else if (now - m_PhaseStartMs > kSwitchTimeoutMs)
                {
                    Fail("Tactility's radio did not turn off");
                }
                break;
            case Phase::TurningOn:
            {
                const RadioState state = State();
                if (state == RADIO_STATE_ON)
                {
                    m_Phase = Phase::On;
                    DekiLora::DekiLoRa::SetCurrent(this);
                    DEKI_LOG_INFO("Tactility LoRa: listening on %.3f MHz, SF%d, %.1f kHz, %d dBm, %.1f%% duty cycle",
                                  m_Config.frequencyHz / 1e6, m_Config.spreadingFactor, m_Config.bandwidthHz / 1e3,
                                  m_Config.txPowerDbm, static_cast<double>(m_Config.dutyCyclePercent));
                }
                else if (state == RADIO_STATE_ERROR)
                {
                    Fail("Tactility's radio failed to start");
                }
                else if (now - m_PhaseStartMs > kSwitchTimeoutMs)
                {
                    Fail("Tactility's radio did not turn on");
                }
                break;
            }
            case Phase::On:
                Collect(now);
                break;
            case Phase::Stopped:
                break;
        }
    }

    // Gives the radio back. The game has none after.
    void Shutdown()
    {
        if (m_Phase == Phase::Stopped)
        {
            return;
        }
        if (DekiLora::DekiLoRa::GetCurrent() == this)
        {
            DekiLora::DekiLoRa::SetCurrent(nullptr);
        }
        Release();
        m_Phase = Phase::Stopped;
    }

    bool Send(const uint8_t* data, size_t size) override
    {
        if (m_Phase != Phase::On || !data || size == 0 || size > 255 || MillisecondsUntilCanSend() > 0)
        {
            return false;
        }
        RadioTxId id = 0;
        if (radio_transmit(m_Device, data, size, &id) != ERROR_NONE)
        {
            return false;
        }
        const uint32_t now = NowMs();
        m_TxId = id;
        m_SendAirtimeMs = TimeOnAirMs(size);
        m_SendStartedMs = now;
        m_DutyCycle.Started(now, m_SendAirtimeMs, m_Config.dutyCyclePercent);
        m_Sending = true;
        return true;
    }

    bool IsSending() const override { return m_Sending; }

    uint32_t MillisecondsUntilCanSend() const override
    {
        const uint32_t now = NowMs();
        if (m_Sending)
        {
            const uint32_t sinceStart = now - m_SendStartedMs;
            return sinceStart < m_SendAirtimeMs ? m_SendAirtimeMs - sinceStart : 1;
        }
        return m_DutyCycle.MillisecondsLeft(now);
    }

    uint32_t TimeOnAirMs(size_t size) const override
    {
        return DekiLora::LoRaTimeOnAirMs(m_Config.spreadingFactor, m_Config.bandwidthHz, m_Config.codingRate,
                                         kPreambleLength, size);
    }

    bool Receive(DekiLora::LoRaPacket& packet) override
    {
        if (m_Queue.empty())
        {
            return false;
        }
        packet = std::move(m_Queue.front());
        m_Queue.pop_front();
        return true;
    }

    DekiLora::LoRaSettings Settings() const override
    {
        DekiLora::LoRaSettings s;
        s.frequencyHz = m_Config.frequencyHz;
        s.spreadingFactor = m_Config.spreadingFactor;
        s.bandwidthHz = m_Config.bandwidthHz;
        s.codingRate = m_Config.codingRate;
        s.txPowerDbm = m_Config.txPowerDbm;
        s.dutyCyclePercent = m_Config.dutyCyclePercent;
        return s;
    }

    uint32_t PacketsSent() const override { return m_Sent; }
    uint32_t PacketsReceived() const override { return m_Received; }
    // Tactility's driver drops packets with a bad CRC without saying.
    uint32_t PacketsCorrupt() const override { return 0; }

private:
    enum class Phase
    {
        Waiting,     // for a radio, or for whoever holds it to let go
        TurningOff,  // left on by its last holder
        TurningOn,
        On,
        Stopped,  // failed, or the game is over
    };

    TactilityLoRaConfig m_Config;
    Phase m_Phase = Phase::Waiting;
    uint32_t m_PhaseStartMs = 0;
    uint32_t m_LastTryMs = 0;
    bool m_Tried = false;
    std::string m_LastBusyOwner;
    bool m_SaidNoRadio = false;

    Device* m_Device = nullptr;
    bool m_Acquired = false;
    TaskEventGroup m_Group{};
    RadioRxEventSubscription m_RxSub{};
    RadioTxEventSubscription m_TxSub{};
    bool m_RxSubscribed = false;
    bool m_TxSubscribed = false;

    bool m_Sending = false;
    RadioTxId m_TxId = 0;
    uint32_t m_SendStartedMs = 0;
    uint32_t m_SendAirtimeMs = 0;
    DekiLora::LoRaDutyCycle m_DutyCycle;

    uint32_t m_Sent = 0;
    uint32_t m_Received = 0;
    std::deque<DekiLora::LoRaPacket> m_Queue;

    RadioState State() const
    {
        RadioState state = RADIO_STATE_ERROR;
        radio_get_state(m_Device, &state);
        return state;
    }

    void Enter(Phase phase)
    {
        m_Phase = phase;
        m_PhaseStartMs = NowMs();
    }

    void TryTake()
    {
        if (!m_Device)
        {
            // Radios can come later: an add-on the kernel finds once plugged.
            m_Device = FindLoRaRadio();
            if (!m_Device)
            {
                if (!m_SaidNoRadio)
                {
                    DEKI_LOG_INFO("Tactility LoRa: this device has no LoRa radio");
                    m_SaidNoRadio = true;
                }
                return;
            }
        }

        const error_t claim = radio_acquire(m_Device, kOwner);
        if (claim != ERROR_NONE)
        {
            char owner[RADIO_OWNER_NAME_MAX_LENGTH + 1] = {};
            if (radio_get_owner(m_Device, owner, sizeof(owner)) != ERROR_NONE)
            {
                std::strncpy(owner, "another app", sizeof(owner) - 1);
            }
            if (m_LastBusyOwner != owner)
            {
                m_LastBusyOwner = owner;
                if (std::strcmp(owner, kMeshOwner) == 0)
                {
                    DEKI_LOG_WARNING("Tactility LoRa: the mesh (Meshtastic or MeshCore) is using the radio; the game "
                                     "gets it once the mesh is turned off in Tactility");
                }
                else
                {
                    DEKI_LOG_WARNING("Tactility LoRa: the radio is in use by %s", owner);
                }
            }
            DekiLora::DekiLoRa::SetBusy(owner);
            return;
        }

        m_Acquired = true;
        m_LastBusyOwner.clear();
        DekiLora::DekiLoRa::SetCurrent(nullptr);
        m_RxSubscribed = radio_rx_event_subscribe(&m_RxSub, &m_Group, m_Device) == ERROR_NONE;
        m_TxSubscribed = radio_tx_event_subscribe(&m_TxSub, &m_Group, m_Device) == ERROR_NONE;
        if (!m_RxSubscribed || !m_TxSubscribed)
        {
            Fail("could not listen to Tactility's radio");
            return;
        }

        if (State() != RADIO_STATE_OFF)
        {
            // Modulation and settings change only while it is off.
            radio_set_enabled(m_Device, false);
            Enter(Phase::TurningOff);
            return;
        }
        ConfigureAndTurnOn();
    }

    bool SetParameter(RadioParameter parameter, int32_t value)
    {
        const error_t error = radio_set_parameter(m_Device, parameter, value);
        if (error == ERROR_NONE)
        {
            return true;
        }
        const RadioRegion region = radio_get_region(m_Device);
        if (error == ERROR_OUT_OF_RANGE && region != RADIO_REGION_UNSET)
        {
            Fail(std::string("Tactility's radio region ") + radio_region_to_string(region) + " does not allow the " +
                 ParameterName(parameter) + " " + std::to_string(value));
        }
        else
        {
            Fail(std::string("Tactility's radio refused the ") + ParameterName(parameter) + " " +
                 std::to_string(value) + ": " + error_to_string(error));
        }
        return false;
    }

    void ConfigureAndTurnOn()
    {
        const error_t modulation = radio_set_modulation(m_Device, RADIO_MODULATION_LORA);
        if (modulation != ERROR_NONE)
        {
            Fail(std::string("Tactility's radio would not do LoRa: ") + error_to_string(modulation));
            return;
        }
        // Every setting deki-lora's packets depend on, since the mesh leaves
        // its own behind (a longer preamble, listen-before-talk).
        if (!SetParameter(RADIO_PARAMETER_FREQUENCY, static_cast<int32_t>(m_Config.frequencyHz)) ||
            !SetParameter(RADIO_PARAMETER_BANDWIDTH, static_cast<int32_t>(m_Config.bandwidthHz)) ||
            !SetParameter(RADIO_PARAMETER_SPREADING_FACTOR, m_Config.spreadingFactor) ||
            !SetParameter(RADIO_PARAMETER_CODING_RATE, m_Config.codingRate) ||
            !SetParameter(RADIO_PARAMETER_SYNC_WORD, m_Config.syncWord) ||
            !SetParameter(RADIO_PARAMETER_PREAMBLE_LENGTH, kPreambleLength) ||
            !SetParameter(RADIO_PARAMETER_POWER, m_Config.txPowerDbm))
        {
            return;
        }
        // Listen-before-talk would delay sends past what the duty cycle
        // counts; deki-lora's other radio has none.
        radio_set_parameter(m_Device, RADIO_PARAMETER_LBT, 0);

        const error_t on = radio_set_enabled(m_Device, true);
        if (on != ERROR_NONE)
        {
            const RadioRegion region = radio_get_region(m_Device);
            if (on == ERROR_OUT_OF_RANGE && region != RADIO_REGION_UNSET)
            {
                Fail(std::string("the frequency, bandwidth and power do not fit one band of Tactility's radio region ") +
                     radio_region_to_string(region));
            }
            else
            {
                Fail(std::string("Tactility's radio would not turn on: ") + error_to_string(on));
            }
            return;
        }
        Enter(Phase::TurningOn);
    }

    // Received packets and finished sends.
    void Collect(uint32_t now)
    {
        RadioRxEvent rx;
        while (radio_rx_event_poll(&m_RxSub, &rx) == ERROR_NONE)
        {
            DekiLora::LoRaPacket packet;
            packet.data.assign(rx.data, rx.data + rx.length);
            packet.rssi = rx.rssi;
            packet.snr = std::isnan(rx.snr) ? 0.0f : rx.snr;  // NAN when the modem does not say
            if (m_Queue.size() >= kQueueLimit)
            {
                m_Queue.pop_front();
            }
            m_Queue.push_back(std::move(packet));
            ++m_Received;
        }

        RadioTxEvent tx;
        while (radio_tx_event_poll(&m_TxSub, &tx) == ERROR_NONE)
        {
            if (!m_Sending || tx.id != m_TxId)
            {
                continue;
            }
            switch (tx.state)
            {
                case RADIO_TRANSMISSION_STATE_TRANSMITTED:
                    ++m_Sent;
                    m_Sending = false;
                    break;
                case RADIO_TRANSMISSION_STATE_TIMEOUT:
                case RADIO_TRANSMISSION_STATE_ERROR:
                case RADIO_TRANSMISSION_STATE_CHANNEL_BUSY:
                    m_Sending = false;
                    break;
                default:
                    break;
            }
        }
        // A send whose end never came is let go, as the SX1262 driver does.
        if (m_Sending && now - m_SendStartedMs > m_SendAirtimeMs * 2 + 2000)
        {
            m_Sending = false;
        }

        if (State() == RADIO_STATE_ERROR)
        {
            Fail("Tactility's radio failed");
        }
    }

    void Release()
    {
        if (m_RxSubscribed)
        {
            radio_rx_event_unsubscribe(&m_RxSub);
            m_RxSubscribed = false;
        }
        if (m_TxSubscribed)
        {
            radio_tx_event_unsubscribe(&m_TxSub);
            m_TxSubscribed = false;
        }
        if (m_Device)
        {
            if (m_Acquired)
            {
                // Off, as the mesh leaves it: whoever takes it next sets it up.
                radio_set_enabled(m_Device, false);
                radio_release(m_Device);
                m_Acquired = false;
            }
            device_put(m_Device);
            m_Device = nullptr;
        }
        m_Sending = false;
        m_Queue.clear();
    }

    void Fail(const std::string& why)
    {
        DEKI_LOG_ERROR("Tactility LoRa: %s; no radio", why.c_str());
        if (DekiLora::DekiLoRa::GetCurrent() == this)
        {
            DekiLora::DekiLoRa::SetCurrent(nullptr);
        }
        Release();
        m_Phase = Phase::Stopped;
    }
};

// Made once, like the other drivers the boot scene starts. The update keeps
// calling it after ShutdownLoRa(), which leaves it stopped.
TactilityLoRaRadio* s_Radio = nullptr;

}  // namespace

void StartLoRa(const TactilityLoRaConfig& config)
{
    if (s_Radio)
    {
        return;
    }
    s_Radio = new TactilityLoRaRadio(config);
    s_Radio->Update();  // takes the radio now when it is free
    Deki::Engine::GetInstance().RegisterUpdate(
        [](uint32_t)
        {
            if (s_Radio)
            {
                s_Radio->Update();
            }
        });
}

void ShutdownLoRa()
{
    if (s_Radio)
    {
        s_Radio->Shutdown();
    }
}

}  // namespace DekiTactility

#else

namespace DekiTactility
{

void StartLoRa(const TactilityLoRaConfig&) {}
void ShutdownLoRa() {}

}  // namespace DekiTactility

#endif
