# OpenHaldex Gen5 edition - release notes

A version of [OpenHaldex-C6](https://github.com/Forbes-Automotive/OpenHaldex-C6) for the Gen 5 0CQ
(MQB) Haldex only: one built-in map, CAN sleep set up by itself, updates over the air from this fork.

How a release is made: bump `FW_VERSION` in `include/OpenHaldexC6_ver.h` and `"fs"` in
`data/version.json` to the same number, add a section for it below, and push to the `gen5` branch.
The cloud build compiles it and publishes it to the `gen5-ota` branch, where the controller's
OTA page finds it. The text of the section becomes the release notes on the OTA page. A heading
with "(beta)" makes a beta release: only listed when "Show beta / older versions" is ticked.

Version numbers are the upstream version the edition is built on, then the edition's own release
number: 11.00.17.1, 11.00.17.2 ... and 11.00.18.1 after an upstream update.

## 11.00.17.1 - 2026-12-04

First Gen5 edition release, built on OpenHaldex-C6 11.00.17. Gen 5 0CQ only. Built-in Expert map,
the mode from the first boot: full lock from 60 % throttle up to 100 mph, tapering to 50 % at
180 mph; under 60 % throttle the lock rises in a straight line from 0 %, so light throttle and car
parks get little. CAN sleep rebuilt as a deep park: both CAN controllers stop and the chip sleeps
until the next frame once the car's bus goes quiet; set up by itself the first time the car is
left. Follow Handbrake on. Updates come from this fork; the official releases stay listed as the
way back. A unit coming from another build gets the map and these settings once.
