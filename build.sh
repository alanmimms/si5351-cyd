#!/bin/bash

export ZEPHYR_BASE=$(pwd)/zephyr
west build -p always -b esp32_devkitc/esp32/procpu
west flash

