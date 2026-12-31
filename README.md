<p align="center"><img src="docs/banner.png" alt="RoninDesk, a peer-to-peer remote desktop app for Windows. Pair once, then just connect."></p>

<h1 align="center">RoninDesk: fast peer-to-peer remote desktop for Windows</h1>

<p align="center">
<b><a href="../../releases/latest">Download</a></b> ·
<b><a href="https://roninspect.github.io/RoninDesk/">Website</a></b> ·
<a href="#why-it-is-different">Why it is different</a> ·
<a href="#get-started">Get started</a> ·
<a href="#ronindesk-rustdesk-or-anydesk">Compare</a> ·
<a href="#while-you-are-connected">Options</a> ·
<a href="#problems-and-fixes">Problems and fixes</a> ·
<a href="#questions">Questions</a> ·
<a href="#build-it-yourself">Build it</a>
</p>

**Your other PC, as if you were sitting at it.** RoninDesk is a fast, native remote desktop app with its own private, encrypted line between your PCs. Use it for remote access to your home or office PC, with full mouse and keyboard control. There is no public ID for strangers to dial, no account, no port forwarding and no VPN to install.

It is written in [Blood](https://blood-lang.org), a new language that compiles to native code. C talks to Windows and the graphics card, and Rust with [iroh](https://github.com/n0-computer/iroh) makes the connection.

## Why it is different

### ⚡ Built for speed: low latency, up to 60 fps

Everything between your hand and the other screen is made to be short:

- **Native code, no browser inside.** The whole setup file is 9 MB.
- **The graphics card does the heavy work.** The screen is captured there and, where the card supports it, compressed there too.
- **Your mouse and keyboard go first.** They never wait behind the video.
- **Never plays catch-up.** On a slow line it skips old frames and shows you what is happening *now*.
- **Up to 60 frames a second**, with quality that adjusts itself to your line.

> **14 ms** from screen to screen at **60 fps** in 1920 x 1080. Measured with both ends on one PC, so your network's own delay comes on top. You see your real number live, in the bar at the top.

### 🔒 Peer-to-peer: a private line, not a phone number

Most remote desktop apps give your PC an ID number. Anyone who has it can knock, and a password or an Accept button has to stop them.

RoninDesk has no number. When you pair, your two PCs swap **cryptographic keys**, and from then on the key *is* the address:

1. **No guessing.** Your PC does not search the network or try addresses. It asks for one exact key, and only the PC that holds it can answer.
2. **The straightest path.** iroh opens a direct, encrypted peer-to-peer line between the two, even through home routers (NAT), with no port forwarding. If a network blocks that, an encrypted relay carries it, and it moves to a direct line when it can.
3. **Strangers get nothing.** A PC you did not pair is refused before it sees a single pixel.

It is the idea behind a private network like Tailscale, built into the app, for just your PCs.

### 🎯 Made for your own PCs

- **Pair once.** One short code, one time.
- **Unattended access.** Nobody has to be at your other PC. It lets you in by itself, also after a restart.
- **See before you connect.** It shows whether your other PC is online.
- **You can tell at a glance.** The moving background is grey, and bursts into colour once you are connected.

## RoninDesk, RustDesk or AnyDesk?

Looking for an AnyDesk, TeamViewer or RustDesk alternative? They are bigger and do more. RoninDesk does one job: connecting **your own** Windows PCs.

| | RoninDesk | RustDesk, AnyDesk |
|---|---|---|
| **Made for** | Your own PCs | Your own PCs, and helping other people |
| **How you reach a PC** | Pair once, then its key is the address | An ID number, plus a password or an Accept button |
| **Who can try to connect** | Only PCs you paired | Anyone who has the ID |
| **Works on** | Windows | Windows, Mac, Linux and phones |
| **Clipboard, sound, files** | Not yet | Yes |

**Choose RoninDesk** if you have two Windows PCs and want a direct, private connection without IDs or accounts. **Choose the others** if you need a Mac or a phone, want to send files, or help friends with their PC.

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

**Do I need Windows Pro?**
RoninDesk does not use the Remote Desktop feature of Windows, which only lets you into Pro editions, so it should not matter. It has been tested on Windows 11 Pro, not on Home yet.

**Can I use it to help someone else?**
It is not made for that. A paired PC can be controlled whenever it lets others in, so only pair PCs that are yours.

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
