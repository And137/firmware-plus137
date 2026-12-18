#pragma once
#include "BluetoothCommon.h"

class NimbleBluetooth : BluetoothApi
{
  public:
    void setup();
    void shutdown();
    void deinit();
    void clearBonds();
    bool isActive();
    bool isConnected();
    /// fw+ 13725: a phone is connected, is still setting the link up (pairing) or was connected a moment ago
    bool isLinkActive();
    int getRssi();
    void sendLog(const uint8_t *logMessage, size_t length);
    bool startAdvertising(); // false when the stack refused (the caller retries)
    bool isDeInit = false;

  private:
    void setupService();
};

void setBluetoothEnable(bool enable);