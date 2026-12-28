---
title: 'Settings'
sidebar_label: 'Overview'
sidebar_position: 1
---

# Settings

C-Stitch preferences are generated from `src/settings/stitchsettings.kcfg` and stored with KDE KConfig. The settings dialog can load saved startup values, reset to defaults, copy values from the current UI state, and save new startup values.

Important performance settings:

- **Loading threads / eye** controls Wuffs face-loader workers and is constrained to multiples of four.
- **Encoding threads / eye** controls how many frames are saved at the same time. More threads can speed up 8K output when the processor has cores left. Each thread can hold two frames in memory, which is 0.5 GB at 8K.
- Stereo mode runs each eye independently, so these counts apply per eye.
- **Compression** is for PNG only. It changes the saving time and the file size, never the pixels:
  - 0 to 3 is the fastest.
  - 4 to 6 takes slightly longer and usually gives smaller files. The default is 6.
  - 7 to 9 takes the longest. Only some images get a little smaller, for example noisy ones.
