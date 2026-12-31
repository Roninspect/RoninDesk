<p align="center"><img src="docs/banner.png" alt="RoninDesk: see and control your other PC. Pair once, then just connect."></p>

<p align="center">
<b><a href="../../releases/latest">Download</a></b> ·
<a href="#get-started">Get started</a> ·
<a href="#while-you-are-connected">Options</a> ·
<a href="#problems-and-fixes">Problems and fixes</a> ·
<a href="#questions">Questions</a> ·
<a href="#build-it-yourself">Build it</a>
</p>

RoninDesk is a small remote desktop app for **your own Windows PCs**. Sit at one, use the other, whether it is in the next room or on another network. There is no account to make, no router to set up and no VPN to install.

It is written in [Blood](https://blood-lang.org), a new programming language, with C for the Windows parts and Rust for the network.

## Why use it

- **Set up once.** Pair your two PCs with a short code. They remember each other from then on.
- **See before you connect.** It shows whether your other PC is online.
- **Nobody has to be there.** Your other PC can let you in by itself, without anyone pressing Accept.
- **Direct when possible.** Your PCs talk straight to each other. A relay steps in only when they cannot.
- **Out of the way.** It starts with Windows and waits next to the clock.
- **You can tell at a glance.** The moving background is grey, and turns to colour once you are connected.

## Get started

You need two PCs with 64-bit Windows. It was made and tested on Windows 11.

### 1. Install it on both PCs

Download **RoninDesk Setup** from the [latest release](../../releases/latest), open it and press **Install**.

> [!NOTE]
> The file is not signed, so Windows may say "Unknown publisher" or "Windows protected your PC". In the second case, choose **More info**, then **Run anyway**.

### 2. Pair them

You only do this once. The code works one time and runs out after 10 minutes.

| On one PC | On the other PC |
|:---:|:---:|
| Press **Show a code** | Press **Enter a code**, type it, press **Pair** |
| <img src="docs/2-code.png" width="330" alt="A pairing code, with a Copy code button"> | <img src="docs/2-enter.png" width="330" alt="A box for the code, with Paste, Pair and Cancel buttons"> |

### 3. Open the door on the PC you want to control

On that PC, set **Let my other PC in** to **On** and choose **Yes** when Windows asks.

Without this step, that PC shows as **Offline**. It stays on after a restart, so you do it once.

### 4. Connect

| Wait for **Online and ready**, press **Connect** | You are in |
|:---:|:---:|
| <img src="docs/3-ready.png" width="330" alt="The other PC is online and the Connect button is blue"> | <img src="docs/4-connected.png" width="330" alt="Connected: the background is now in colour"> |

The other PC's screen opens in its own window, and your mouse and keyboard work there. The PC being controlled shows a small sign saying so.

Want to skip the button? Set **Connect by itself** to **On**.

## While you are connected

Press **F11** for full screen. While the other PC's window is active, all keys go there, even **Alt+Tab** and the **Windows** key. To get back to your own PC, press **F11** to leave full screen and click any other window.

Click the small bar at the top of the screen window to open the options:

<p align="center"><img src="docs/5-options.png" width="425" alt="The options: network, data, picture, quality, frames a second, keep numbers on, full screen, disconnect"></p>

| Option | Choose |
|---|---|
| **Quality** | **Auto** adjusts to your connection. **Sharp** is best for reading text. **Fast** is best on a slow line |
| **Frames a second** | **60** is smoother. **30** uses less data |
| **Keep numbers on** | **On** keeps the speed and delay in view |
| **Disconnect** | Ends the connection |

If the line drops, leave the window open: it keeps trying to get back.

**To make it faster:** use a network cable or 5 GHz Wi-Fi on both PCs, and check that the top bar says **Direct**. If it says **Relay**, or the picture lags, choose **Fast** and **30**.

## Problems and fixes

| What you see | What to do |
|---|---|
| **Offline** | On the other PC, check that it is awake, has internet, and has **Let my other PC in** set to **On** |
| **Online, but already in use** | Someone is connected to it already. Only one connection works at a time |
| **It no longer knows this PC** | Press **Remove**, then pair again |
| **Let in is set up but stopped** | On that PC, turn **Let my other PC in** off, then on |
| The code is not accepted | Codes run out after 10 minutes. Press **Show a code** for a new one and leave it on screen until the PCs are paired |
| The window disappeared | Closing it only puts it away. Look for the icon next to the clock, under the **^** arrow |

Still stuck? [Open an issue](../../issues) and say what you see on both PCs.

## Questions

**Do both PCs need to be on the same Wi-Fi?**
No. They can be on different networks in different places. Both just need internet.

**Can it wake a sleeping PC?**
No. For a PC you want to reach at any time, turn off sleep in Windows' power settings.

**Can I control it in both directions?**
Yes. Set **Let my other PC in** to **On** on both. Whoever presses **Connect** is the one in control.

**How do I close it completely?**
Right-click its icon next to the clock and choose **Quit**. If **Let my other PC in** is on, that PC can still be reached. Turn that off too if you do not want it.

**How do I uninstall it?**
In Windows, go to **Settings → Apps → Installed apps → RoninDesk → Uninstall**. Your keys and pairings stay in `C:\ProgramData\RoninDesk`. Delete that folder as well to remove everything.

## Is it safe?

- Only PCs you paired can get in. This is checked on every connection with secret keys that never leave your PC.
- Everything sent between your PCs is encrypted, also when it goes through a relay.
- To find each other, your PCs use the public servers of the [iroh](https://github.com/n0-computer/iroh) project. Those servers see connection details such as IP addresses, but not your screen.

> [!WARNING]
> A PC you pair with gets **full control** when **Let my other PC in** is on. Only pair PCs that are yours, and never give a code to someone who asks for one. This is a young hobby project, and nobody has audited its security.

## Not there yet

- Shared clipboard, sound, file transfer and a second monitor
- Not fully tested: the Windows sign-in screen, very slow lines, and uninstalling

## Build it yourself

Install [Blood](https://blood-lang.org) 0.0.28, [Rust](https://rustup.rs), LLVM/Clang, and the Visual Studio C++ Build Tools with the Windows SDK. Make sure `blood`, `cargo` and `clang` are on your PATH, then run:

```powershell
.\build.ps1
```

This makes `RoninDesk Setup.exe`. The first time takes about 5 minutes. To run the tests, use `blood test` in `remote\app`.

| Folder | What is in it |
|---|---|
| `remote/app/src` | The app: window, pairing, connection and background (Blood) |
| `remote/app/native` | Screen capture, video, mouse and keyboard, tray and service (C) |
| `remote/link` | The encrypted connection, built on iroh (Rust) |
| `remote/setup` | The installer (C) |
