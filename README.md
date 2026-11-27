# ESP32-S3-Touch-AMOLED-1.75C

[English](README.en.md)

微雪 1.75 英寸圆屏开发板的定制固件与配套应用。左右滑动切换 DeepSeek 和小智，下滑打开设置。

- 查看 DeepSeek 余额、今日消费和近七日用量趋势。[deepseek-usage](deepseek-usage/)
- 长按 PWR 或屏幕上的表情说话，小智通过蓝牙连接 iPhone。[xiaozhi](xiaozhi/)
- 短按 BOOT 开始听写，板子通过局域网发送音频，Mac 助手把文字填入当前输入框。[mac-dictation](mac-dictation/)

## 界面

| DeepSeek 面板 | 小智回复 |
| :---: | :---: |
| <img src="docs/screenshots/deepseek.png" width="250" alt="DeepSeek 余额、消费圆环与七日趋势"> | <img src="docs/screenshots/xiaozhi.png" width="250" alt="小智点阵表情与居中回复"> |

| Mac 听写 | 显示与声音 |
| :---: | :---: |
| <img src="docs/screenshots/mac-dictation.png" width="250" alt="Mac 听写的音频波形与电平"> | <img src="docs/screenshots/settings.png" width="250" alt="亮度、音量、自动息屏和光谱气泡设置"> |

界面由固件代码渲染，使用示例数据。

## 构建

- 构建固件时，启用 ESP-IDF 6.1.1 环境并运行 `./xiaozhi/firmware/build.sh`。
- 构建 iPhone 应用时，运行 `./xiaozhi/ios/build-opus.sh`，再用 Xcode 打开 `xiaozhi/ios/XiaozhiPhone.xcodeproj`。
- 构建 Mac 助手时，用 Homebrew 安装 `opus` 后运行 `./mac-dictation/macos/build.sh`。
