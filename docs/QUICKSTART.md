# BirdBox quickstart

Get a BirdBox onto your home WiFi, placed so it can see birds, identifying
species through iNaturalist, and checked over the first few days. The setup
takes about an hour, then a few days of watching. The full specification is
[FSD_BirdBox.md](../FSD_BirdBox.md); the day-to-day guide is the
[user guide](USER-GUIDE.md).

## 1. Power on

Connect the power supply. The box starts its own WiFi network the first time.

## 2. Connect it to your WiFi

1. On a phone or laptop, join the WiFi network **`BirdBox-Config`** with the
   password **`birdbox1234`**.
2. A setup page should open. If it does not, browse to **`http://192.168.4.1/`**.
3. On the setup page, press **Scan Networks**, tap your home WiFi (or type its
   name as the SSID), enter its password, and press **Connect & Save**.
   Leave **Automatic (DHCP)** selected unless you want the box to keep one fixed
   address; then choose **Static IP** and enter the address details.
   The page then shows **Connected!** and **Your BirdBox is at
   `http://<ip>`**, for example `http://192.168.10.218`. The dialog shows the IP
   address the box received from your router.
   **Write this address down.** You need it in step 4.

   ![The BirdBox WiFi setup page](images/wifi-setup.png)
4. Press **Reboot now**. The box restarts and joins your home network. Then
   reconnect your phone to your home WiFi, not to `BirdBox-Config`.
   If you do not press it, the box restarts by itself after the page stops
   checking in for 10 minutes.
5. Open the address you wrote down in step 3 (for example
   `http://192.168.10.218/`). If it does not open, try
   **`http://birdbox.local/`** instead. Some Android phones do not resolve
   `.local`; in that case, look up the box's IP in your router's list of
   connected devices.

Check the box answers at `http://<ip>/api/status`. It reports the firmware
version, the IP address and whether an SD card is present (`sdPresent`).

> **Change the setup password** under the **WiFi** tab once the box is on your
> network. The web page has no login, so keep the box on your home network and
> do not forward its port to the internet.

## 3. The SD card for images

Already fitted in the camera unit.

## 4. Place the camera

The box can only identify what the camera sees, so placement matters most.

- **Mount distance:** in **Settings**, choose **Camera mount distance**.
  *Close* means the bird fills much of the frame, *Medium* and *Distant* mean
  it is smaller. Pick the one that matches where the birds will land.
- **Angle:** face the perch, slightly downward. Birds in the lower part of the
  frame are usually easiest to identify.
- **Image orientation:** if the picture is upside down, turned sideways or
  reversed (text or a perch on the wrong side), correct it on **Live** with the
  **Rotation** menu and the **Mirror** boxes (horizontal ↔ and vertical ↕) until
  it looks like the real scene. The rotation is also in **Settings**. Set them
  once after mounting, then check the photos in **Gallery** match the scene.
- **Light:** keep the sun behind the camera. Direct sun into the lens washes the
  image out, and the frame changes a lot between morning and evening.
- **Background:** keep moving leaves and branches out of the frame where you
  can. They trigger false visits.

**Check the image before you leave it:**

1. Open **Live**. The picture should be sharp and show the perch.
2. Wave a hand in front of the perch and watch **Debug**. The frame counter
   should keep rising. If it stops, the camera or the detector is not running.
3. After a visit, open **Gallery**. The photo should show the bird clearly
   enough to name it.

Leave the sensitivity alone until you have seen a few days of visits. Those choices are yours; the [user guide](USER-GUIDE.md)
explains what each one does.

## 5. Set the detection zone

The detection zone is the part of the picture the box watches for birds. The
rest is ignored, so you can leave out moving leaves, the sky or a neighbour's
feeder.

1. Open **Live** and press **Edit detection zone**.
2. The picture is divided into an 8 × 8 grid. A green cell is watched; a grey
   cell is ignored. Press a cell to switch it.
3. Use **All on** and **All off** to start from a clean state, then switch the
   cells you need.
4. Press **Save zone**. To leave without saving, press **Cancel**.

Keep the perch and the landing area watched, and turn off the cells that show
only moving branches or sky. Make the change once the camera is mounted, and
check it on **Live** while a bird is on the perch.

## 6. Create an iNaturalist account

BirdBox sends its photos to iNaturalist's online identification service, which
needs a logged-in account.

1. Sign up at **https://www.inaturalist.org/signup**. Choose the username
   carefully; it appears on your observations.
2. Confirm the email address from iNaturalist's message.
3. Log in once at **https://www.inaturalist.org/login** to check the account
   works.

**Put the login in BirdBox:**

1. Open the box's web page and go to **Settings**.
2. Enter your iNaturalist username and password, then save.
   In the same section, tick **Identify new birds with iNaturalist first**.
   It is off by default. When it is on, iNaturalist identifies each new visit
   first, and this is the mode the box is meant to run in. When it is off and
   no cloud provider is set, new visits stay unidentified.
3. The box stores the login on the device and renews its access token by
   itself, so you do not paste anything daily.

> **Security note:** the password is stored on the device unencrypted. Anyone
> who can read the board's flash memory can recover it. Use a password you are
> comfortable storing there, and do not reuse one you use elsewhere.

After a visit, check the species on **Live** or in **Gallery**. If a visit is
not identified, **Debug** gives the reason.

## 7. Check the clock and the rest of Settings

- **Clock.** The box gets the time from the internet (NTP). Without internet
  access its clock stays at 1970 and photos are not filed under a date. Check
  `clockSrc` in `/api/status` reads `ntp`.
- **Timezone.** The default is Central European time (Norway). Captures are
  named in local time.
- **Motion sensitivity.** Start at the default and adjust it after you have
  seen a few visits.
- **Night mode.** In the dark the camera sleeps and detection pauses. Live then
  says *Night mode*, which is normal.
- **SD retention cap** (default 80 %). When the card is this full, the oldest
  photos are deleted to make room.

## 8. Updates

The box checks GitHub once a day for a newer release and shows a note in the
header when one exists.

1. Download the newest `BirdBox_esp32s3_vX.Y.Z.bin` from the
   [GitHub releases](https://github.com/SEspe/BirdBox/releases) page.
2. Open the **OTA** tab, choose the file and upload it. The box reboots into the
   new version and rolls back by itself if the new version does not start.
3. Reload the page with a changed query string, for example
   `http://birdbox.local/?v=2`. A plain reload can show the old page from the
   browser cache.

## Troubleshooting

| Symptom | What to try |
|---|---|
| `BirdBox-Config` does not appear | Wait a minute after power-on, then power-cycle the box. |
| The setup page does not open | Browse to `http://192.168.4.1/` directly. |
| `birdbox.local` does not open | Use the IP address from your router instead. |
| Live view is black | Check the camera cable and the power supply. Try a full power cycle. |
| Live says *Night mode* | Normal in the dark. It returns in daylight. |
| No photos are saved | Check the microSD card is seated in its slot (`sdPresent` should be `true`). |
| Photos are filed under a 1970 date | The box has no internet time. Check its network connection (`clockSrc`). |
| Visits are not identified | Check the iNaturalist login in Settings, then **Debug** for the reason. |

For anything else, look at the **Debug** tab first, then the
[changelog](../FSD_BirdBox_CHANGELOG.md).
