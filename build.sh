#!/bin/bash

export ZEPHYR_BASE=$(pwd)/zephyr
west build -b esp32_devkitc/esp32/procpu
west flash

