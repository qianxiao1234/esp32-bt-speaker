# ESP32 蓝牙音箱（A2DP Sink + 歌词显示）

基于 ESP-IDF 6.3 的 A2DP 蓝牙音箱：手机蓝牙连上后播放音乐，I2S 输出到功放，ST7735 小屏显示歌名 / 歌手 / 歌词。

## 功能

- **A2DP Sink**：接收手机蓝牙音频，SBC 解码，44.1kHz 立体声 I2S 输出
- **歌曲信息**：通过 AVRCP 获取歌名、歌手、歌词，显示在屏幕上
  - 兼容网易云音乐（`歌名 - 歌手`）和酷狗音乐（`歌手-歌名`）两种元数据格式
  - 歌词逐行滚动，滚到末尾右对齐停止；长度越长滚动越快
- **中文显示**：基于 GNU Unifont 的全 BMP 点阵字库（`hzk16.bin`，2MB），支持中文、生僻字、《》（）等符号，英文按基线对齐
- **屏幕**：ST7735 160×80，三行显示（歌名白 / 歌手青 / 歌词绿），无歌曲数据时显示蓝牙连接状态

## 硬件

| 模块 | 接 ESP32 |
|---|---|
| I2S 功放（NS4168 等）BCLK | GPIO26 |
| I2S 功放 LRCLK/WS | GPIO27 |
| I2S 功放 DATA/DIN | GPIO25 |
| ST7735 SCK | GPIO18 |
| ST7735 MOSI | GPIO23 |
| ST7735 DC | GPIO21 |
| ST7735 RST | GPIO19 |
| ST7735 CS | GPIO5 |
| ST7735 BLK | GPIO22 |

供电：音频模块 VCC 接 3.3V（注意有些 I2S DAC 模块需要 5V，按模块规格来），与屏幕共地。
若换用 I2S 转 3.5mm DAC 模块（PCM5102 / CS4344 等），接同样的 BCLK/LRCLK/DATA 三根线即可，固件不用改；买之前确认模块是否需要 MCLK（本固件不输出 MCLK）。

## 编译与烧录

需要 ESP-IDF v6.3（项目依赖的 `bt_app_core_utils` 等组件通过 `${IDF_PATH}` 引用 IDF 自带例程）。

```bash
. $IDF_PATH/export.sh
idf.py set-target esp32
idf.py build
# 分区表变了需整片烧 bootloader / 分区表 / app / 字库
idf.py -p PORT flash
```

`idf.py flash` 默认不烧 `hzk16.bin`（字库是独立分区 type=0x50，地址 0x190000）。手动烧录命令：

```bash
python -m esptool --chip esp32 -b 460800 --port PORT \
  --before default-reset --after hard-reset write-flash \
  0x1000 build/bootloader/bootloader.bin \
  0x8000 build/partition_table/partition-table.bin \
  0x10000 build/a2dp_sink_stream.bin \
  0x190000 hzk16.bin
```

分区布局（4MB flash）：app 1.5MB @ 0x10000，字库 2MB @ 0x190000。

## 字库

`hzk16.bin` 由 `gen_unifont.py` 从 GNU Unifont 生成，按 Unicode 码点直接索引（每字 32 字节 = 16×16 点阵）。ASCII 按基线对齐、左对齐占 8px；CJK 居中占 16px。如需重新生成：

```bash
pip install pillow
python gen_unifont.py   # 修改脚本里的 OUT 路径指向项目目录
```

## 蓝牙连接

手机在**系统蓝牙设置**里搜索 `ESP32_BT_SPEAKER` 并配对。A2DP 连接由手机发起（音箱是 sink 被动方），配对后手机通常会记住设备、下次自动回连；若不自动连，关开手机蓝牙触发即可。

高清 codec（aptX / LDAC / AAC）不在原生 ESP-IDF 支持范围内（官方栈只有 SBC），本固件使用 SBC。
