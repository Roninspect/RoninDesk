<p align="center"><img src="docs/logo.png" width="96" alt="RoninDesk logo"></p>
<h1 align="center">RoninDesk</h1>
<p align="center">See and control your other Windows PC. Pair once with a code, then just connect.<br>
Written in <a href="https://blood-lang.org">Blood</a>, with C for the Windows parts and Rust for the network.</p>

<p align="center">
<img src="docs/1-start.png" width="24%" alt="First start: show a code or enter a code">
<img src="docs/2-code.png" width="24%" alt="A pairing code with a Copy button">
<img src="docs/3-ready.png" width="24%" alt="The other PC is online, with a Connect button">
<img src="docs/4-connected.png" width="24%" alt="Connected: the background turns to colour">
</p>

The background is grey while you are not connected and turns to colour when you are. It moves, and it reacts to your mouse.

## What it does

- **Pair once.** One PC shows a code, the other types it. After that they know each other.
- **No account, no port forwarding, no separate VPN.** The PCs connect directly when they can, even from different networks, and go through a relay when they cannot.
- **Shows whether your other PC is online**, and can connect to it by itself.
- **Works when nobody is there**, once you switch on *Let my other PC in*.
- **Lives next to the clock** and starts with Windows.
- **Options while connected:** quality, 30 or 60 frames a second, live fps, delay and data use.

## Install

1. Download **RoninDesk Setup.exe** from the [latest release](../../releases/latest).
2. Open it and choose **Yes** when Windows asks. The file is not signed, so Windows shows "Unknown publisher" and SmartScreen may warn about it.
3. Press **Install**, then **Finish**. Do the same on your other PC.

<img src="docs/0-setup.png" width="480" alt="RoninDesk Setup">

You need 64-bit Windows. It was made and tested on Windows 11.

## How to use it

### 1. Pair your two PCs (only once)

1. On one PC press **Show a code**. **Copy code** copies it for you.
2. On the other PC press **Enter a code**, type or **Paste** it, and press **Pair**.

A code works once, for 10 minutes.

### 2. Let yourself in

On the PC you want to **control**, set **Let my other PC in** to **On** and choose **Yes** when Windows asks. This adds a Windows service, so that PC can be reached whenever it is on. Set it to **Off** to stop it.

### 3. Connect

On the PC you are sitting at, wait for **Online and ready** and press **Connect**. Whoever starts the connection is the one in control. Set **Connect by itself** to **On** to skip this step next time.

### 4. While you are connected

<img src="docs/5-options.png" width="340" align="right" alt="The options panel">

Click the small bar at the top of the screen window to open the options.

| Option | What it does |
|---|---|
| Quality | **Auto** follows your line, **Sharp** favours detail, **Fast** favours speed |
| Frames a second | **30** uses less data, **60** is smoother |
| Keep numbers on | Leaves fps and delay showing |
| Full screen | Also **F11** |
| Disconnect | Ends it |

Closing the main window only puts RoninDesk away. To end it, right-click its icon next to the clock and choose **Quit**.

<br clear="right">

### Tips for a fast connection

- Use a cable or 5 GHz Wi-Fi on both PCs.
- Look at the top bar: **Direct** is fast, **Relay** is slower.
- On a slow line choose **Fast** and **30**.

### Something is wrong?

| You see | Try |
|---|---|
| Offline | Check that the other PC is on, awake and online, and that *Let my other PC in* is **On** there |
| Already in use | Another connection is open. End that one first |
| It no longer knows this PC | Remove it from the list and pair again |
| "Let in is set up but stopped" | Turn *Let my other PC in* off, then on |

### Remove it

Windows **Settings → Apps → Installed apps → RoninDesk → Uninstall**. Your keys and paired PCs stay in `C:\ProgramData\RoninDesk`; delete that folder too if you do not want them.

## How it keeps others out

- Every PC has its own secret keys, made on that PC. Only a PC you paired is let in, and that is checked on every connection.
- Everything between the two PCs is encrypted, also through a relay.
- Finding each other and relaying use the public servers of the [iroh](https://github.com/n0-computer/iroh) project. They cannot see your screen, but they do handle connection details such as IP addresses.

**A PC with *Let my other PC in* switched on can be fully controlled by the PC you paired it with. Only pair PCs that are yours.** This is a young hobby project and nobody has audited its security.

## What is not there yet

No shared clipboard, sound, file transfer or second monitor. Not fully tested yet: the sign-in screen, very slow lines, and uninstalling.

## Build it yourself

You need [Blood](https://blood-lang.org) 0.0.28, [Rust](https://rustup.rs), LLVM/Clang, and the Visual Studio C++ Build Tools with the Windows SDK. With `blood`, `cargo` and `clang` on your PATH:

```powershell
.\build.ps1
```

Run the tests from `remote\app` with `blood test`.

| Folder | What is in it |
|---|---|
| `remote/app/src` | The app: window, pairing, sessions, background (Blood) |
| `remote/app/native` | Screen capture, video, input, tray and service (C) |
| `remote/link` | The encrypted connection, on top of iroh (Rust) |
| `remote/setup` | The installer (C) |
