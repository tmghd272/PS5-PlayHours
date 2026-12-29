<p align="center">
  <img src="assets/icon.png" width="96"/>
</p>

<h1 align="center">PlayHours</h1>

<h3 align="center">A PS5 payload that adds play time to your games, controlled from a web page.</h3>
<h4 align="center">(For jailbroken PS5 consoles. Tested on firmware 14.42.)</h4>

---

## Preview
<p align="center">
  <img src="assets/library_preview.png" width="600"/>
</p>
<p align="center">
  <img src="assets/add_time_preview.png" width="400"/>
  <img src="assets/settings_preview.png" width="400"/>
</p>

---

## How it works

* The payload moves the console clock back by the time you want to add, starts the game, restores the clock and closes the game. The PS5 records the session itself.
* `app.db` is only read. PlayHours loads a copy into memory and never writes to the console database.
* While a session runs the clock is wrong. If the payload is stopped before restoring it, the next launch restores it, as long as the console has not restarted.

---

## Installation and Setup

* Send `playhours.elf` to your ELF loader (port `9021`):

```powershell
$b=[IO.File]::ReadAllBytes("$HOME\Downloads\playhours.elf")
$c=New-Object Net.Sockets.TcpClient("0.0.0.0",9021); $s=$c.GetStream(); $s.Write($b,0,$b.Length); $c.Close()
```

* Open `http://0.0.0.0:2729/` (your PS5 IP), or the **PlayHours** shortcut on the home screen.
* Select the user that is signed in on the console, pick a game and enter the time to add.
* When it finishes, start the game again to apply the time.
* Before another run, sign out and back in, then relaunch the game so the pending time applies.

| Setting | Default |
| --- | --- |
| Game launch | Automatic |
| Delay before launch | 5 seconds |
| Game close | Automatic |
| Delay before closing | 5 seconds |
| Session length | 10 seconds |

---

## Manual mode

If added time does not count, use **Manual** at the top of the web page. You start and close the game yourself.

1. Open the web page on a phone or PC, not the console's browser.
2. Press **Manual**, enter the hours and press **Rewind clock**.
3. Start the game.
4. While the game is running, press **Restore clock**. The clock is set to the time of the phone or PC.
5. Close the game.

Do not reload the page between **Rewind clock** and **Restore clock**.

---

## Building

Needs [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) and npm (used to fetch the SQLite source).

```sh
PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk ./build.sh
```

| Path | Contents |
| --- | --- |
| `src/main.c` | Payload |
| `src/assets.S` | Embeds the icon and web page |
| `web/index.html` | Web interface |
| `assets/` | Icon and previews |

---

## Misc

* If port `2729` is taken, the next free port up to `2758` is used. The notification shows the address.
* Sending a new payload replaces the running one, unless a session is in progress.
* If the clock is wrong, open **Settings** and use **Sync from internet** or **Sync with this device**.
* A system error (CE-108262-9) can appear when the clock changes. Select **OK**.
* Logs are in `/data/playhours/`. **Activity** > **Download report** saves them as one file, including the kernel log captured during each run. Close any klog viewer first.

---

## Credits

* [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)
* [PS5-Sync-Clock](https://github.com/Zubastic/PS5-Sync-Clock) for the clock method
* [ps5-payload-manager](https://github.com/itsPLK/ps5-payload-manager) for the home screen shortcut method
* [SQLite](https://sqlite.org/)

---

## Disclaimer

This payload changes the system clock and play time records. Use it at your own risk.

Created by TMGHD272 in C
