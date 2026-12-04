<p align="center">
  <img src="images/splash_top.png" width="600" alt="Pikmin 3DS">
</p>

<h1 align="center">Pikmin 3DS</h1>

<p align="center">
  Pikmin (GameCube) running natively on New 3DS.<br>
  Installs to your HOME Menu with one QR code scan.
</p>

<p align="center">
  <a href="https://github.com/pikminbaby/pikmin3ds/releases/latest"><b>⬇ Download the latest version</b></a>
</p>

---

## 📲 Install (one scan)

1. On your 3DS, open **FBI**.
2. Go to **Remote Install → Scan QR Code**.
3. Scan this code and press **Yes**.

<p align="center">
  <img src="qr.png" width="280" alt="QR code for the latest Pikmin 3DS release">
</p>

Pikmin 3DS appears on your HOME Menu. **To update, scan the same code again**: it always gives you the newest version.

No camera? Download `pikmin3ds.cia` from [Releases](https://github.com/pikminbaby/pikmin3ds/releases/latest), copy it to your SD card and install it with FBI.

## ✅ What you need

| | |
|---|---|
| **Console** | New 3DS, New 3DS XL or New 2DS XL (the original 3DS / 2DS doesn't have the power) |
| **Software** | Custom firmware (Luma3DS) and FBI |
| **Game** | **Your own** Pikmin GameCube disc dump, in a folder called `pikmin` in the root of your SD card |

```
SD card
└─ pikmin
   └─ (your Pikmin disc dump goes here)
```

You only set up the `pikmin` folder once. Updates don't touch it, and your saves are kept.

> **No game files are included or provided, and none will be shared.** Please don't ask, and don't post links to them here.

## ✨ Features

- Runs on the 3DS GPU, at full speed on New 3DS hardware
- Live radar map on the bottom screen: your Onions, the ship and ship parts
- Saves to your SD card
- HOME Menu icon, banner and jingle

<p align="center">
  <img src="images/splash_bottom.png" width="420" alt="Bottom screen field guide">
</p>

## 🐞 Reporting bugs

1. When something looks wrong, press **SELECT** on that screen. It saves a screenshot to the log.
2. Take these two files from the `pikmin` folder on your SD card:
   - `pikmin_log.txt`
   - `watchdog.txt`
3. [Open an issue](https://github.com/pikminbaby/pikmin3ds/issues/new/choose) and attach them, with a sentence about what happened.

## 🙏 Credits

- Built on the community **Pikmin decompilation** and the **Open Nectar** PC port.
- 3DS port published by **@ungernsternberglover**.

Pikmin is a trademark of Nintendo. This is an unofficial fan project, not affiliated with or endorsed by Nintendo.
