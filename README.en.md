# ESP32-S3-Touch-AMOLED-1.75C

[简体中文](README.md)

Custom firmware and companion apps for the Waveshare 1.75-inch round AMOLED board. Swipe horizontally between DeepSeek and Xiaozhi, or swipe down for settings.

- View your DeepSeek balance, today’s spend, and seven days of usage. [deepseek-usage](deepseek-usage/)
- Hold PWR or the on-screen face to talk to Xiaozhi through your iPhone over Bluetooth. [xiaozhi](xiaozhi/)
- Tap BOOT to dictate. The board streams audio over the local network, and the Mac helper inserts the transcript into the active text field. [mac-dictation](mac-dictation/)

## Screenshots

| DeepSeek dashboard | Xiaozhi reply |
| :---: | :---: |
| <img src="docs/screenshots/deepseek.png" width="250" alt="DeepSeek balance, spending ring, and seven-day usage chart"> | <img src="docs/screenshots/xiaozhi.png" width="250" alt="Xiaozhi dot-matrix face and centered reply"> |

| Mac dictation | Display and sound |
| :---: | :---: |
| <img src="docs/screenshots/mac-dictation.png" width="250" alt="Mac dictation waveform and audio level"> | <img src="docs/screenshots/settings.png" width="250" alt="Brightness, volume, screen timeout, and bubble settings"> |

The screenshots show the firmware UI rendered with sample data.

## Build

- For the firmware, activate ESP-IDF 6.1.1 and run `./xiaozhi/firmware/build.sh`.
- For iPhone, run `./xiaozhi/ios/build-opus.sh` and open `xiaozhi/ios/XiaozhiPhone.xcodeproj` in Xcode.
- For Mac, install `opus` with Homebrew and run `./mac-dictation/macos/build.sh`.
