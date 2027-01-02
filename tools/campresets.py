#!/usr/bin/env python3
"""The sizes iOS may ask of this phone's cameras.

    campresets.py ORIGINAL OUT

Rewrites the 4S's AVCaptureSession.plist (MediaToolbox.framework/N94) for the
plug-in user/h2isp: WT88047 rear only, 1632 x 1224 (the front device is
dropped until its sensor answers), one pixel format, and
sensor, capture and preview the same everywhere and not turned, so that
Celestial does not need the 4S's scaler. Flash, torch, HDR, focus points,
stabilization and face detection by hardware are not there. An exposure point
is offered although the plug-in does nothing with it: the Camera app sets one
when the preview starts, without asking, and is thrown out if there is none
(-[PLCameraController _autofocus:autoExpose:], crash of 2026-12-23).

The front camera's PreviewVideoMirror goes too: Celestial hands it to the 4S's
rotator, fails and starts the camera over for ever (_livesource_
setupVideoScalerForPreview, run of 2026-12-23); the plug-in mirrors instead.
"""
import plistlib
import sys

SIZE = {1: (1632, 1224), 2: (800, 600)}    # back OV8865 + front OV2680 (WT88047)
KEEP = ("Common", "Photo", "High", "Medium", "Low", "640x480", "352x288")
FORMAT = "420f"


def main():
    with open(sys.argv[1], "rb") as f:
        d = plistlib.load(f)
    for dev in d["AVCaptureDevices"]:
        size = SIZE.get(dev.get("position"))
        if not size:
            continue                        # the microphone
        w, h = size
        for k in list(dev):
            if k.startswith("AVCaptureSessionPreset") and k[len("AVCaptureSessionPreset"):] not in KEEP:
                del dev[k]
        for k in ("focusModes", "hdrSupported", "stabilizationSupported",
                  "rawCaptureSupported", "faceDetectionSupported",
                  "FocusPointOfInterestWindowSize", "FocusCenterWindowSize"):
            dev.pop(k, None)
        if dev.get("position") == 1:
            dev["hasFlash"] = True
            dev["hasTorch"] = True
            dev["flashModes"] = [0, 1, 2]
            dev["torchModes"] = [0, 1]
        else:
            for k in ("flashModes", "torchModes", "hasFlash", "hasTorch"):
                dev.pop(k, None)
        dev["exposurePointOfInterestSupported"] = True
        dev["exposureModes"] = [2]          # by itself, all the time
        dev["whiteBalanceModes"] = [2]
        dev["formats"] = [{"Width": w, "Height": h, "MinFrameRate": 1, "MaxFrameRate": 30}]
        for k, preset in dev.items():
            if not k.startswith("AVCaptureSessionPreset"):
                continue
            o = preset.setdefault("LiveSourceOptions", {})
            port = o.get("VideoPort")
            o.clear()
            for part in ("Sensor", "Capture", "Preview"):
                o[part] = {"Width": w, "Height": h, "PixelFormatType": FORMAT}
            o["MinFrameRate"], o["MaxFrameRate"] = 15, 30
            if port:
                o["VideoPort"] = port
            if "Description" in preset:
                preset["Description"] = "surnia %s %dx%d" % (dev["localizedName"], w, h)
    with open(sys.argv[2], "wb") as f:
        plistlib.dump(d, f, fmt=plistlib.FMT_XML)


main()
