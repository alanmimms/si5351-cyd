# Overview

This project pairs a Chinese manufactured and truly excellent Cheap
Yellow Display (CYD) with the versatile, and yet annoying limited
Si5351 digital direct synthesis chip. The CYD's P3 connector has GND,
IO22, IO27, and 3.3V, on it -- despite the existence of so-called "CYD
schematic" that says otherwise. We configure these GPIO pins as SDA
and SCL for I2C and use the 3.3V to power the Si5351 board.


