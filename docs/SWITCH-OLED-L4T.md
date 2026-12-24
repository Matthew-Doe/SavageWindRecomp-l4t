# Switch OLED development notes

[Build for the Switch](../README.md#build-for-l4t) · [Landfall](https://github.com/Matthew-Doe/landfall-l4t)

Savage Wind translates the game's code to AArch64 and brings its threads, handles, sound and input. Landfall takes over the GPU and the display for the graphics code of the game's own SDK. The Vulkan renderer stays for PCs: the driver in L4T R32.7.4 lacks extensions it needs.

## Test a change

```sh
make ARCH=aarch64 LANDFALL_DIR=/path/to/landfall-l4t B=build/landfall-host-tests test-landfall
```

This runs on a PC. Then try the change on the Switch, with the runtime and the game library from the same build and a copy of your save. Look at the picture, sound, input, and whether the desktop comes back. `LANDFALL_LOG_FRAMES=0` leaves the lines written for every frame out of the log.

## Not tested yet

A playthrough to the end, docked mode, and Switch models other than the OLED.
