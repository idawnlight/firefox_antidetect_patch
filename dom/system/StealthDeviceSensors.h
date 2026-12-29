/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_StealthDeviceSensors_h
#define mozilla_StealthDeviceSensors_h

#include "mozilla/StaticPrefs_zoom.h"

namespace mozilla {

// Suppress host HAL motion/orientation/proximity/light sensor registration and
// event dispatch while leaving device.sensors.* prefs enabled so WebIDL
// constructors (DeviceMotionEvent, DeviceOrientationEvent, ondevicemotion,
// ondeviceorientation) stay intact.
inline bool StealthSuppressHostSensors() {
  return StaticPrefs::zoom_stealth_sensors_suppress_host();
}

}  // namespace mozilla

#endif  // mozilla_StealthDeviceSensors_h
