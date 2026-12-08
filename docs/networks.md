# Known networks

The TV remembers up to five Wi-Fi networks in the EEPROM sector (the stock file system is not touched), most recently used first.

- **Boot:** it scans, then joins the first known network that is in range, trying the most recently used first (15 seconds each). Networks that don't show up in the scan (hidden ones) are tried afterwards, 8 seconds each. If none works within a minute it opens the **SmallTV-Live** setup network, and in setup mode it tries the known networks in turn every two minutes.
- **First boot of this firmware:** the network stored by the previous firmware is adopted, so an update keeps the TV online.
- **`/wifi`** (setup mode, or within 10 minutes of power-on): *Save and join now* stores the network and restarts into it, as before. *Add for later* only stores it, so a network that isn't in range yet can be added from where the TV is today. *Forget* removes one.
- The status page lists the known networks.
