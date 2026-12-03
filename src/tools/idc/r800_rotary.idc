# r800keys' virtual rotary (r800_rotary): the grabbed tizen_detent bezel,
# re-sent for scrolling in apps and lists. Without this file InputReader
# ignores the device (no classes) and the bezel scrolls nothing in apps.
# Same as tizen_detent.idc except for a larger scroll step.
device.type = rotaryEncoder

# 24 detents per turn = 3.82 per radian
device.res = 3.8197

# Twice tizen_detent.idc's step (a quarter turn scrolls one screen height):
# tuned by hand on an SM-R800, -0.25 felt too slow for the bezel's 24 clicks.
device.scalingFactor = -0.5

device.internal = 1
