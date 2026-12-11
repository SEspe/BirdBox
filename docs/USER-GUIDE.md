# BirdBox user guide

The web page on the box is the whole interface: open its address in any
browser on your home network. For setup, read the [quickstart](QUICKSTART.md)
first. The specification is [FSD_BirdBox.md](../FSD_BirdBox.md).

The page has eight tabs: **Live, Gallery, Stats, Settings, Maintenance, Debug,
WiFi** and **OTA**. Some labels are translated (Norwegian), and Debug text stays
in English.

## Live

The live picture from the camera, updated continuously.

- **Detection on/off.** The button pauses motion detection for maintenance.
  Visits are not recorded while it is off. Detection turns back on after a
  reboot.
- **Snapshot to SD.** Saves the current frame to the card.
- **Edit detection zone.** Lets you choose the area the detector watches. The
  zone and the sensitivity are yours to tune; the spec says what each does.
- **Rotation and mirror.** Turn or flip the picture for how the camera is
  mounted. These change only the view, not the photos saved.
- **Stream rate.** Full, medium (2 fps) or low (1 fps). Lower rates reduce load
  and heat. The box allows two live viewers at once.
- **Status line.** Shows the time and its source (`ntp` once the clock is set),
  the Wi-Fi signal, memory, uptime, the SD card, and the chip temperature. The
  temperature turns amber when the chip runs warm, and the stream is then
  capped to protect the camera.

## Gallery

Photos grouped by day. Each day shows how many photos it holds.

- Open a day, then a photo. Each visit can have several frames; the gallery
  shows them together.
- **Relabel** (✎) changes the species of a visit. **Confirm** (✓) marks the
  identification as correct. **Identify** (✨) asks the cloud tier to identify
  a visit, if you have enabled one in Settings.
- Your corrections feed the statistics and any future retraining. Use them
  freely; they never change the photos themselves.

## Stats

Visit statistics, built from the visit log on the card.

- **Totals and daily, hourly and species breakdowns.** The daily and hourly
  views respect the statistics reset point.
- **Year statistics.** The best visits of each species for a chosen year, read
  straight from the visit log.
- **Reset.** Moves the reset point to now. Photos and the visit log are kept.
  Year statistics are read from the visit log, so a reset does not change them.
  To clear them, see *Erase* under Maintenance.

## Settings

Everything the box stores on the device.

- **Camera mount distance.** Close, medium or distant. Match it to where birds
  land.
- **Motion sensitivity, follow-up frames, cool-down, and the detection
  quarantine after a reboot.** Change these only after you have seen a few
  visits.
- **Night mode.** The camera sleeps in the dark and detection pauses until
  light returns.
- **Timezone** and **clock** (set from the internet).
- **SD retention cap** (default 80 %). The oldest photos are deleted when the card
  is this full.
- **Species identification.** The iNaturalist login, the region filter (all
  species, or Norway only), and an optional cloud tier (Claude or Gemini, with
  its own API key).
- **Home Assistant.** Publishes the box's readings over MQTT. Enter the host,
  port and login of your broker.
- **Settings backup.** Downloads the settings as a file, without passwords or
  API keys, and restores them on another box.

## Maintenance

Actions on the card. Read each one before you press it.

- **Delete all photos** on a chosen day. The visit log is kept.
- **Wipe day (photos + stats).** Deletes the day's photos and its visit-log rows.
- **Run SD card test.** Writes and reads back 1 MB and checks every byte. Each
  run adds a row to the SD health log.
- **Download SD health log.** The history of those tests, as a CSV file.
- **Back up logs.** The whole log folder (visit logs and their companions) as a
  tar file.
- **Back up captures for one day.** One day's photos as a tar file. A day with
  many photos takes a long time over Wi-Fi; a card reader on a computer is much
  faster for large amounts.
- **Erase all photos and statistics.** Deletes every photo and every statistics
  log on the card. The SD health log and the settings are kept. You must type
  `ERASE` to confirm, and it cannot be undone. Make a backup first if you want to
  keep anything.
- **Factory reset.** Erases the settings, the saved WiFi network, and the stored
  iNaturalist login and cloud keys, then reboots. Photos on the card are not
  touched.

Backups and erasing both refuse to run while an event is being saved or
identified, and only one backup runs at a time. Try again in a moment if you see
that message.

## Debug

Read-only information for diagnosing the box: detection, the camera, the SD
card, memory, temperatures, and the identification queue. Each row has a healthy
value; the [telemetry reference](TELEMETRY.md) explains every field. Read it
before drawing a conclusion from a number.

## WiFi

On first setup, the box shows this page on its own network (`BirdBox-Config`).

![The first-time WiFi setup page](images/wifi-setup.png)


- The two saved networks and the one the box is using.
- **Radio transmit power.** Lower steps reduce the Wi-Fi power draw, which helps
  a supply that sags. Full is the default.
- **Static IP.** Set a fixed address so the box keeps the same one after a
  restart.

## OTA

Upload a new firmware file (`BirdBox_esp32s3_vX.Y.Z.bin`) from the
[releases page](https://github.com/SEspe/BirdBox/releases). The box reboots
into it and rolls back if it does not start. After an update, reload with a
changed query string (for example `?v=2`) so the browser does not keep the old
page.

## Home Assistant

When enabled, the box publishes its readings as entities: visits, identified
species, temperatures, memory, stream sessions and the day counters. It
publishes a daily total for the day's counters and a running total for visits.
Discovery is automatic once the broker is set.

## Keeping the card healthy

- Run the SD card test now and then, and download the health log to see a trend.
  One reading on its own says little.
- If the box reports *Auto-recoveries* in Debug, the card has had errors and
  been recovered. Consider a new card.
- Back up photos you want to keep before the retention cap deletes them.
