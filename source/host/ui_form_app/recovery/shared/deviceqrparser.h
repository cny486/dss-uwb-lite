#pragma once

#include <QString>

struct DeviceQrCode {
    QString uuidSuffix;
    QString uuidDisplay;

    bool isValid() const { return !uuidSuffix.isEmpty(); }
};

// Parses the device QR formats used by the mini program.  The six-character
// suffix is the stable lookup key used by the device-status service.
DeviceQrCode parseDeviceQrCode(const QString &raw);
