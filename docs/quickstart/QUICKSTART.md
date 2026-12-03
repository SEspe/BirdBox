# BirdBox quickstart

Get a BirdBox running on your home WiFi, placed so it can see birds, identifying
species through iNaturalist, and checked over the first few days. About an hour
for the setup, then a few days of watching. Full details are in
[FSD_BirdBox.md](../../FSD_BirdBox.md).

## 1. What you need

- A BirdBox board (ESP32-S3 with a camera module and a microSD card)
- A microSD card, formatted FAT32
- Power, and a phone or laptop with WiFi
- Your home WiFi name and password
- An internet connection for the box (species ID and clock sync both need it)
- An iNaturalist account (step 4 shows how)

## 2. WiFi setup

![Setup in three steps](images/setup-flow.svg)

1. Power the box. On first boot it starts its own WiFi network called
   **`BirdBox-Config`**.
2. On your phone or laptop, join `BirdBox-Config` with the password
   **`birdbox1234`**. A setup page opens. If it doesn't, browse to
   `192.168.4.1`.
3. On the setup page, pick your home WiFi from the list, enter its password,
   and save. The box restarts and joins your home network.
4. Browse to **`http://birdbox.local/`**. If that doesn't resolve (some Android
   phones don't support `.local`), look up the box's IP in your router's client
   list and browse to `http://<that-ip>/`.

Check the box answers at `http://<ip>/api/status`. It reports the firmware
version, the IP, and whether the SD card is present (`sdPresent`).

> The setup password is the factory default. Change it under the **WiFi** tab
> once the box is on your network. The web page itself has no login, so keep
> the box on your home network and don't forward its port to the internet.

## 3. Choose the camera position

![Camera position for a good view](images/camera-placement.svg)

The box only identifies what the camera sees, so placement matters most.

- **Distance:** about 20–30 cm from the perch or feeder. The lens focus is set
  for that distance, so mount the box at that range and check the sharpness on
  Live. In **Settings → Camera mount distance**, choose the option that matches
  (close, for this range).
- **Angle:** face the perch, slightly downward. A bird in the lower two-thirds
  of the frame is usually easiest to identify.
- **Light:** keep the sun behind the camera. Direct sun into the lens washes
  out the image, and the frame changes a lot between morning and evening.
- **Background:** keep moving leaves and branches out of the frame as much as
  you can. They trigger false visits.

**Check the image before you walk away:**

1. Open **Live** and confirm the picture is sharp and shows the perch.
2. Ask a bird to visit, or wave a hand in front of the perch, and watch
   **Debug**. The frame counter should keep rising. If it stops, the camera or
   the detector isn't running.
3. Check **Gallery** after a visit. The photo should show the bird clearly
   enough to name it.

Don't change the detection zone or the confidence settings until you've seen a
few days of visits. Those settings are yours to decide; the spec describes what
each one does.

## 4. Create an iNaturalist account

BirdBox sends its photos to iNaturalist's online identification service, which
needs a logged-in account. You can create one in a few minutes:

1. Go to **https://www.inaturalist.org/signup** on your computer or phone.
2. Enter an email address, a username and a password. Choose the username
   carefully; it appears on your observations.
3. Accept the terms, then complete the sign-up. iNaturalist sends a
   confirmation email. Click the link in it, and follow the prompts until
   you're logged in.
4. Log in once at **https://www.inaturalist.org/login** to confirm the account
   works.

**Put the login in BirdBox:**

1. Open the box's web page and go to **Settings**.
2. Enter your iNaturalist **username** in the *iNaturalist username* field.
3. Enter your iNaturalist **password** in the password field. The box stores it
   on the device and uses it to log in by itself. The API token renews
   automatically, so you don't paste anything daily.
4. Save.

> **Security note:** the password is stored on the device in plain text. The
> Settings page says so. Anyone who can read the board's flash memory can
> recover it. Use an account password you're comfortable storing there, and
> don't reuse a password you use elsewhere. Storage encryption is on the to-do
> list.

After a visit, check the **Live** tab's last identified species or the
**Gallery** label. If identification fails, **Debug** shows the reason.

## 5. Other key settings

- **Timezone** (default `Europe/Oslo`). Captures are named with local time.
- **Clock.** The box gets the time from the internet (NTP). Without internet
  access, its clock stays at 1970 and captures go to a `no-date` folder.
- **Motion sensitivity.** Start at the default. Adjust it after you've seen a
  few visits, not before.
- **Night mode** (Settings). In the dark, the camera sleeps and detection
  pauses. The Live view then says *Night mode* instead of showing an error.
- **Stream / capture JPEG quality** (default Standard). Lower numbers mean
  better quality and bigger files.
- **SD retention cap** (default 80 %). When the card is this full, the oldest
  photos are deleted.
- **Back up the SD card** from time to time if you want to keep every photo.
  The box deletes old photos itself.

## 6. Updates

The box checks GitHub once a day for a newer release and shows a note when one
exists. To update:

1. Download the newest `BirdBox_esp32s3_vX.Y.Z.bin` from the
   [GitHub releases](https://github.com/SEspe/BirdBox/releases) page.
2. Open the **OTA** tab, choose the file, and upload it. The box reboots into
   the new version and rolls back on its own if the new version fails to start.
3. Reload the page with a query string, for example `http://birdbox.local/?v=2`.
   A plain reload can show the old page from the browser cache.

## Troubleshooting

| Symptom | What to try |
|---|---|
| `BirdBox-Config` network doesn't appear | Wait a minute after power-on. Power-cycle the box. |
| Setup page doesn't open | Browse to `192.168.4.1` directly. |
| `birdbox.local` doesn't resolve | Use the IP from your router instead. |
| Live view is black | Check the camera cable and power. Try a hard power cycle. |
| Live says *Night mode* | Normal in the dark. It returns in daylight. |
| No photos saved | Check the microSD card is inserted and formatted FAT32. |
| Photos say `no-date` | The box has no internet time. Check its uplink. |
| Visits stay unidentified | Check the iNaturalist login in Settings, then **Debug** for the reason. |

For anything else, see the **Debug** tab and the
[changelog](../../FSD_BirdBox_CHANGELOG.md).
