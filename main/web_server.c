/* Embedded web UI + REST API (FSD §5, §6). All tabs implemented: Live,
 * Gallery, Stats, Settings, Debug, WiFi, OTA Update.
 *
 * httpd config carries the RemoteStart lessons: lru_purge_enable (v1.35),
 * handler-count headroom + loud registration failures (v1.27). */
#include "web_server.h"
#include "version.h"
#include "wifi.h"
#include "camera.h"
#include "storage.h"
#include "motion.h"
#include "capture.h"
#include "daystat.h"
#include "stats.h"
#include "settings.h"
#include "ha.h"
#include "night.h"
#include "classify.h"
#include "cloud.h"
#include "inat.h"
#include "logo_data.h"   /* BIRD_LOGO: Dompap header logo (data URI) */
#include "cities_data.h" /* CITIES_JS: capital-city dropdown for the iNat geo hint */
#include "species_i18n.h"
#include "target_species.h"
#include "board_config.h"
#include "update_check.h"
#include "csv_field.h"
#include "focus_core.h"      /* manual-focus sharpness score (v3.81) */
#include "tar_core.h"        /* USTAR headers for the SD backup downloads (v3.103) */
#include "thermal_core.h"    /* chip temperature levels with hysteresis (v3.85) */
#include "img_converters.h"  /* fmt2jpg — encode the focus crop */
#include "jpeg_decoder.h"    /* esp_jpeg — decode the full frame for the crop */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_timer.h"
#if CONFIG_HEAP_TRACING
#include "esp_heap_trace.h"   /* leak hunt for the outbound-HTTPS leak (v2.50) */
#endif
#include "esp_system.h"
#include "esp_chip_info.h"    /* hardware identity for the Debug tab (v2.76) */
#include "esp_flash.h"        /* detected flash size + chip ID */
#include "esp_app_desc.h"     /* build date/time + IDF version of this image */
#if CONFIG_SPIRAM
#include "esp_psram.h"        /* detected PSRAM size / init state */
#endif
#include "esp_log.h"
#include "esp_camera.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_core_dump.h"    /* kept panic dump in the coredump partition (GET /api/coredump) */
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "soc/soc_caps.h"
/* Classic ESP32 has no on-die temperature sensor: SOC_TEMP_SENSOR_SUPPORTED is
 * undefined there, and the driver's TEMPERATURE_SENSOR_CONFIG_DEFAULT expands to
 * TEMPERATURE_SENSOR_CLK_SRC_DEFAULT, which does not exist for that target — the
 * exact break that got the esp32 build dropped from CI (v1.39). Guarded rather
 * than removed, so the S3 keeps its reading. */
#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif
#include "driver/gpio.h"
#include "illum.h"

#include <sys/socket.h>   /* recv() peek — detect a stream client's TCP close */
#include <sys/time.h>     /* struct timeval for SO_SNDTIMEO */
#include <errno.h>

static const char *TAG = "web";

/* Clock source for the time shown in the UI (FSD §3.4): "ntp" once SNTP has
 * synced, "manual" when only the browser-time fallback (POST /api/time) set it,
 * "none" before either. */
static bool s_clock_manual = false;

void web_server_note_ntp_sync(void)
{
    if (s_clock_manual) {
        s_clock_manual = false;
        ESP_LOGI(TAG, "SNTP sync landed — clockSrc back to ntp");
    }
}

static void device_time(char *out, size_t n, const char **src)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 < 2020) { if (n) out[0] = '\0'; *src = "none"; return; }
    strftime(out, n, "%Y-%m-%d %H:%M:%S", &tm);
    *src = s_clock_manual ? "manual" : "ntp";
}

/* On-die temperature sensor for the Debug tab / overheat diagnosis (FSD §5).
 * Installed lazily on first /api/sysinfo read. This is the SoC die, not the
 * camera, but it's a solid proxy for whether the box is running hot. Returns
 * -1000 if unavailable. */
#if !SOC_TEMP_SENSOR_SUPPORTED
/* No on-die sensor on this target. -1000 is the established "unavailable"
 * sentinel: the Debug tab renders socTempC <= -100 as "n/a", so the row is
 * simply blank-ish rather than reporting a fake temperature. */
static float soc_temp_c(void) { return -1000.0f; }
#else
static temperature_sensor_handle_t s_tsens;
static float soc_temp_c(void)
{
    if (!s_tsens) {
        /* 20–100 °C: must be a single predefined S3 range (a wider span makes
         * install fail). A running box sits well above 20 °C, so this covers
         * the overheat zone we care about. */
        temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
        esp_err_t err = temperature_sensor_install(&cfg, &s_tsens);
        if (err != ESP_OK) {
            s_tsens = NULL;
            ESP_LOGW(TAG, "temp sensor install failed: %s", esp_err_to_name(err));
            return -1000.0f;
        }
        temperature_sensor_enable(s_tsens);
    }
    float c = -1000.0f;
    esp_err_t err = temperature_sensor_get_celsius(s_tsens, &c);
    if (err != ESP_OK) { ESP_LOGW(TAG, "temp read failed: %s", esp_err_to_name(err)); return -1000.0f; }
    return c;
}
#endif /* SOC_TEMP_SENSOR_SUPPORTED */

/* Public wrapper: ha.c publishes the same reading the Debug tab shows, and
 * the sensor handle is installed lazily above. */
float web_soc_temp_c(void) { return soc_temp_c(); }

/* Chip temperature level, with hysteresis (v3.85, thermal_core.c). Read by
 * /api/status, the stream start and the stream loop, so the level is always
 * current when a viewer asks. */
static therm_level_t s_therm = THERM_OK;
static therm_level_t therm_sample(float *out_c)
{
    float c = soc_temp_c();
    s_therm = therm_next(s_therm, c);
    if (out_c) *out_c = c;
    return s_therm;
}

/* Heap low-water mark, tracked by main.c's housekeeping task (FSD §5) */
extern uint32_t g_heap_min;
extern int64_t  g_heap_min_ts_us;
void guard_last_reboot(uint32_t *count, uint32_t *block, uint32_t *freeb, uint32_t *up);  /* main.c (v2.55) */

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

/* ── WiFi setup page (portal + later the WiFi tab) ──────────────────────── */
static const char WIFI_SETUP_HTML[] =
"<!DOCTYPE html><html><head><meta charset='UTF-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>BirdBox WiFi Setup</title>"
"<style>"
"body{font-family:Arial,sans-serif;background:#16281c;color:#eee;display:flex;"
"justify-content:center;align-items:center;min-height:100vh;margin:0}"
".box{background:#1e3826;border-radius:10px;padding:24px;width:100%;max-width:340px}"
"h2{color:#7fc98b;margin:0 0 14px;font-size:1.2rem}"
"label{display:block;margin:10px 0 4px;font-size:.85rem}"
"input{width:100%;padding:9px;background:#16281c;border:1px solid #444;"
"border-radius:5px;color:#eee;box-sizing:border-box}"
".btn{width:100%;padding:10px;border:none;border-radius:5px;color:#fff;"
"cursor:pointer;font-size:.95rem;margin-top:12px}"
".btn-s{background:#2a4d34;border:1px solid #7fc98b}"
".btn-c{background:#3f8a4f}"
".sts{font-size:.75rem;color:#9ab;min-height:1rem;margin:8px 0 4px}"
".nets{max-height:180px;overflow-y:auto;margin-top:6px}"
".net{background:#2a4d34;border-radius:5px;padding:8px 12px;margin-bottom:4px;"
"cursor:pointer;display:flex;justify-content:space-between;align-items:center;font-size:.85rem}"
".net:hover{background:#356343}"
".meta{font-size:.72rem;color:#aac}"
".lk{color:#7fc98b}"
".note{font-size:.72rem;color:#9ab;margin-top:8px}"
".iplink{display:inline-block;font-size:1.05rem;color:#7fc98b;"
"word-break:break-all;margin:6px 0}"
".logo{width:1.5em;height:1.5em;border-radius:50%;object-fit:cover;"
"vertical-align:-.35em;margin-right:.15em}"
"</style></head>"
"<body><div class='box'>"
"<h2><img class='logo' src='" BIRD_LOGO "' alt=''> " FIRMWARE_NAME " WiFi Setup</h2>"
"<button class='btn btn-s' onclick='doScan()'>&#128246; Scan Networks</button>"
"<div class='sts' id='sts'></div>"
"<div class='nets' id='nets'></div>"
"<form id='wf' onsubmit='return doSave(event)'>"
"<label>SSID</label>"
"<input id='sid' name='ssid' type='text' placeholder='tap network or type' required>"
"<label>Password</label>"
"<input id='pw' name='pass' type='password' placeholder='leave blank if open'>"
"<label><input type='radio' name='mode' value='dhcp' id='pmDhcp' checked onchange='pmChange()'> Automatic (DHCP)</label>"
"<label><input type='radio' name='mode' value='static' id='pmStatic' onchange='pmChange()'> Static IP</label>"
"<div id='pmFields' style='display:none'>"
"<label>IP Address</label><input id='pIp' name='ip' type='text' placeholder='192.168.10.x'>"
"<label>Subnet Mask</label><input id='pMask' name='mask' type='text' value='255.255.255.0'>"
"<label>Gateway</label><input id='pGw' name='gw' type='text' placeholder='192.168.10.1'>"
"<label>DNS Server</label><input id='pDns' name='dns' type='text' placeholder='192.168.10.1'>"
"<div class='note'>Fill in DNS as well: without it the box cannot reach iNaturalist.</div>"
"</div>"
"<button class='btn btn-c' type='submit'>Connect &amp; Save</button>"
"</form>"
"<div id='res' style='display:none'></div>"
"<script>"
"function esc(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;');}"
"function pmChange(){document.getElementById('pmFields').style.display=document.getElementById('pmStatic').checked?'block':'none';}"
"function doSave(e){e.preventDefault();"
"var sid=document.getElementById('sid').value;"
"if(!sid){return false;}"
"var st=document.getElementById('pmStatic').checked;"
"if(st&&!document.getElementById('pIp').value.trim()){alert('Enter the IP address, or choose Automatic (DHCP).');return false;}"
"var pw=document.getElementById('pw').value;"
"document.getElementById('wf').style.display='none';"
"var r=document.getElementById('res');r.style.display='block';"
"r.innerHTML='<div class=\"sts\">Connecting to '+esc(sid)+'\\u2026 this can take ~20s.</div>'+"
"'<p class=\"note\">Your phone may briefly drop off <b>BirdBox-Config</b> while "
"the box joins the network \\u2014 if it does, just reconnect to "
"<b>BirdBox-Config</b> and the address will appear here.</p>';"
"var body='ssid='+encodeURIComponent(sid)+'&pass='+encodeURIComponent(pw);"
"body+='&mode='+(st?'static':'dhcp');"
"if(st){['ip','mask','gw','dns'].forEach(function(k){body+='&'+k+'='+encodeURIComponent(document.getElementById('p'+k.charAt(0).toUpperCase()+k.slice(1)).value.trim());});}"
"fetch('/wifi-save',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})"
".then(function(r){if(!r.ok){return r.text().then(function(t){"
"document.getElementById('res').innerHTML='<div class=\"sts\" style=\"color:#f88\">&#10060; Not saved: '+esc(t)+'</div>"
"<p><button class=\"btn btn-c\" onclick=\"location.reload()\">Try again</button></p>';});}"
"if(st){done(document.getElementById('pIp').value.trim());}else{setTimeout(poll,2000);}"
"}).catch(function(){setTimeout(poll,2000);});return false;}"
"function pst(){return fetch('/api/portal-status').catch(function(){return fetch('http://birdbox.local/api/portal-status');});}"
"function poll(){"
"pst().then(function(r){return r.json();}).then(function(s){"
"var r=document.getElementById('res');"
"if(s.state==='connected'){done(s.ip);}"
"else if(s.state==='failed'){"
"r.innerHTML='<div class=\"sts\" style=\"color:#f88\">&#10060; Couldn&#39;t connect \\u2014 "
"check the password and try again.</div>"
"<button class=\"btn btn-c\" onclick=\"location.reload()\">Try again</button>';}"
"else{setTimeout(poll,1500);}"
"}).catch(function(){setTimeout(poll,1500);});}"
"function done(ip){"
"document.getElementById('res').innerHTML="
"'<div class=\"sts\" style=\"color:#7fc98b\">&#9989; Connected!</div>'+"
"'<p style=\"font-size:.9rem\">Your BirdBox is at</p>'+"
"'<a class=\"iplink\" href=\"http://'+ip+'\">http://'+ip+'</a>'+"
"'<p><button class=\"btn btn-c\" id=\"rbNow\">Reboot now</button></p>'+"
"'<p class=\"note\">Press Reboot now to move the box onto your home WiFi. "
"Then reconnect your phone to your home WiFi and open that address "
"(or http://birdbox.local/). The box also restarts by itself if this page "
"stops checking in for 10 minutes.</p>';"
"var rb=document.getElementById('rbNow');"
"if(rb){rb.onclick=function(){rb.textContent='Rebooting\\u2026';fetch('/api/portal-confirm',{method:'POST'}).catch(function(){});};}"
"setInterval(function(){pst().catch(function(){});},4000);}"
"function doScan(){"
"var st=document.getElementById('sts');"
"st.textContent='Scanning\\u2026';"
"document.getElementById('nets').innerHTML='';"
"fetch('/api/scan').then(function(r){return r.json();})"
".then(function(a){"
"st.textContent=a.length+' network'+(a.length!==1?'s':'')+' found';"
"var c=document.getElementById('nets');"
"a.forEach(function(n){"
"var d=document.createElement('div');d.className='net';"
"d.innerHTML='<span>'+esc(n.ssid)+'</span>"
"<span class=meta>'+n.rssi+'dBm "
"'+(n.auth?'<span class=lk>&#128274;</span>':'open')+'</span>';"
"d.onclick=function(){document.getElementById('sid').value=n.ssid;};"
"c.appendChild(d);});}).catch(function(){"
"st.textContent='Scan failed \\u2014 try again';});}"
"</script>"
"</div></body></html>";

/* The four rotation choices, shared by the Live bar and the Settings row so the
 * two can't drift (v2.87 — rotation went back to quarter turns from v2.83's free
 * 0-359 angle). Values stay DEGREES: rot_deg and the s_rotd NVS key are unchanged,
 * only the set of accepted values shrank, so no migration and no ambiguity with
 * the pre-v2.83 quarter-turn enum. */
#define ROT_OPTIONS \
    "<option value='0'>0&deg;</option>" \
    "<option value='90'>90&deg; right</option>" \
    "<option value='180'>180&deg;</option>" \
    "<option value='270'>270&deg; left</option>"

/* Tabbed dashboard (FSD §5): Live/Gallery/Stats/Settings/WiFi implemented;
 * Debug and OTA tabs land with their subsystems. */
static const char INDEX_HTML[] =
"<!DOCTYPE html><html><head><meta charset='UTF-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>BirdBox</title>"
"<style>"
"*{box-sizing:border-box}"
"body{font-family:Arial,sans-serif;background:#16281c;color:#eee;margin:0}"
".hdr{background:#1e3826;padding:12px 20px;display:flex;align-items:center;gap:14px;"
"border-bottom:2px solid #7fc98b}"
".hdr h1{font-size:1.1rem;color:#7fc98b;margin:0}.hdr .v{font-size:.75rem;color:#9ab}"
".hdr .updn{color:#f0c050;margin-left:4px;text-decoration:underline;cursor:pointer}"
".logo{width:1.5em;height:1.5em;border-radius:50%;object-fit:cover;vertical-align:-.35em;"
"margin-right:.15em;box-shadow:0 1px 3px rgba(0,0,0,.35)}"
".tabs{display:flex;background:#1e3826}"
".tab{padding:10px 20px;cursor:pointer;color:#aac;border:none;background:none;"
"font-size:.9rem;border-bottom:3px solid transparent}"
".tab.on{color:#7fc98b;border-bottom-color:#7fc98b;font-weight:bold}"
".tabdd{position:relative;display:inline-block}"
".tabdd-menu{display:none;position:absolute;top:100%;left:0;min-width:100%;z-index:20;background:#1e3826;border:1px solid #3f8a4f;box-shadow:0 4px 12px rgba(0,0,0,.4)}"
".tabdd.open .tabdd-menu{display:block}"
".tabdd-menu button{display:block;width:100%;text-align:left;padding:8px 14px;white-space:nowrap;border:none;background:none;color:#aac;cursor:pointer;font-size:.9rem}"
".tabdd-menu button:hover{background:#2a4d34;color:#fff}"
".pane{display:none;padding:16px;max-width:960px;margin:0 auto}.pane.on{display:block}"
".liveWrap{max-width:960px;margin:0 auto;position:relative;overflow:hidden;"
"border-radius:8px;background:#000;padding-top:75%}"
/* ── Arbitrary view rotation + mirroring (v2.83) ───────────────────────────
 * Any angle 0-359, not just quarter turns, because a camera zip-tied to a
 * branch is rarely level and a 3 deg correction is the common case. Driven by
 * three CSS custom properties set once on <body> by applyView():
 *   --vrot    the angle to apply on screen (0 at exactly 180 — the sensor
 *             already did that one in hardware, so rotating again would
 *             double it)
 *   --vscale  cover factor, so a rotated frame still fills its box instead of
 *             showing black triangles in the corners. Computed in JS from the
 *             real box aspect, since it differs between the live pane and the
 *             thumbnails.
 * Mirroring is NOT here any more (v2.89): the sensor does both mirrors itself,
 * for free, so they land in the stored JPEG and the classifier input too. The
 * old --vmx/--vmy properties are gone rather than pinned to 1, so nothing can
 * quietly re-apply a mirror the sensor has already done. */
".live{position:absolute;top:50%;left:50%;width:100%;"
"transform:translate(-50%,-50%) rotate(var(--vrot,0deg)) scale(var(--vscale,1))}"
/* Image grids (Gallery + the Stats per-species strip). Same variables, so one
 * setting drives every view; the box keeps its 16:9 footprint and the rotated
 * image is scaled to cover it, which keeps the grid tidy at any angle. */
".gitem>a{display:block;position:relative;width:100%;aspect-ratio:16/9;"
"overflow:hidden;background:#000}"
".gitem>a img{position:absolute;top:50%;left:50%;width:100%;height:100%;"
"object-fit:cover;transform:translate(-50%,-50%) rotate(var(--vrot,0deg)) "
"scale(var(--gscale,1))}"
".rotbar{display:flex;align-items:center;gap:8px;margin-bottom:8px}"
".detbadge{position:absolute;top:8px;left:8px;z-index:3;display:none;"
"align-items:center;gap:6px;background:rgba(200,40,40,.9);color:#fff;"
"font-size:.72rem;font-weight:700;letter-spacing:.05em;padding:4px 9px;"
"border-radius:4px}"
".detbadge.on{display:inline-flex}"
".detbadge .dot{width:9px;height:9px;border-radius:50%;background:#fff;"
"animation:detpulse 1s ease-in-out infinite}"
".liveWrap.det{outline:3px solid rgba(220,60,60,.9);outline-offset:-3px}"
/* CLASSIFYING (v2.54): red = frames being captured, yellow = iNat scoring them.
 * Same slot as DETECTING since the two never overlap — capture finishes before
 * the job is queued — so the badge reads as one state machine, not two lamps. */
".clsbadge{position:absolute;top:8px;left:8px;z-index:3;display:none;"
"align-items:center;gap:6px;background:rgba(212,160,23,.92);color:#1b1500;"
"font-size:.72rem;font-weight:700;letter-spacing:.05em;padding:4px 9px;"
"border-radius:4px}"
".clsbadge.on{display:inline-flex}"
".clsbadge .dot{width:9px;height:9px;border-radius:50%;background:#1b1500;"
"animation:detpulse 1s ease-in-out infinite}"
".liveWrap.cls{outline:3px solid rgba(212,160,23,.9);outline-offset:-3px}"
/* FASTBIRD CHECK (v2.56, amber v2.58): the fast-burst backup is being SCORED
 * because the slow frames failed — it's a classification step on the last bird,
 * NOT a new detection, so it's AMBER (classification family), not red, and reads
 * "CHECK" not "DETECTION". A touch more orange than CLASSIFYING to tell them
 * apart; they're mutually exclusive anyway. Shares the top-left slot. */
".fbbadge{position:absolute;top:8px;left:8px;z-index:3;display:none;"
"align-items:center;gap:6px;background:rgba(232,138,20,.94);color:#1b1200;"
"font-size:.72rem;font-weight:700;letter-spacing:.05em;padding:4px 9px;"
"border-radius:4px}"
".fbbadge.on{display:inline-flex}"
".fbbadge .dot{width:9px;height:9px;border-radius:50%;background:#1b1200;"
"animation:detpulse 1s ease-in-out infinite}"
".liveWrap.fb{outline:3px solid rgba(232,138,20,.9);outline-offset:-3px}"
".liveWrap.mot{outline:5px solid #ff2f2f;outline-offset:-5px;"   /* 1s per-trigger motion flash */
"box-shadow:inset 0 0 18px rgba(255,47,47,.6)}"
"@keyframes detpulse{0%,100%{opacity:1}50%{opacity:.25}}"
/* Live-view species overlays (v2.32): CURRENT (bottom-left) = the most recent
 * event's outcome, ephemeral; LAST IDENTIFIED (bottom-right) = the last real
 * species ID, sticky. Both share .livesp; #livesp2 flips to the right edge. */
".livesp{position:absolute;left:8px;bottom:8px;z-index:3;display:none;"
"align-items:center;gap:6px;max-width:46%;background:rgba(16,22,18,.78);"
"color:#eafaef;font-size:.9rem;font-weight:600;padding:5px 11px;border-radius:6px;"
"pointer-events:none;box-shadow:0 1px 4px rgba(0,0,0,.4)}"
"#livesp2{left:auto;right:8px}"
".livesp.on{display:inline-flex}"
".livesp.uncl{opacity:.7;font-style:italic;font-weight:500}"
".livesp .splbl{font-size:.6rem;letter-spacing:.05em;text-transform:uppercase;opacity:.55;"
"font-weight:600;font-style:normal}"
".livesp .spc{font-weight:500;color:#a8d8bb;font-size:.82rem}"
/* Last ID is a link to that event's best frame — inherit the badge's look so it
 * reads as a badge, with a subtle underline as the only affordance (v2.53). */
/* The badge itself is pointer-events:none so it never blocks the video, which
 * also made the anchor inert — re-enable input on the LINK alone (v2.54). */
".livesp .splink{color:inherit;text-decoration:none;display:inline-flex;align-items:center;"
"gap:.35em;pointer-events:auto;cursor:pointer}"
".livesp .splink:hover{text-decoration:underline}"
"#livesp2:has(.splink){pointer-events:auto}"
".livesp .splogo{display:inline-block;width:1.15em;height:1.15em;border-radius:50%;"
"background:url('" BIRD_LOGO "') center/cover;flex:0 0 auto}"
".livesp.pop{animation:livesppop .55s ease}"
"@keyframes livesppop{0%{transform:scale(.8)}55%{transform:scale(1.07)}100%{transform:scale(1)}}"
/* iNaturalist reference photo (v2.92), right edge, vertically centred so it
 * clears the top-right pause/cool-down badges and the bottom-right LAST ID.
 * The heading is STATIC markup, not built in JS, so applyLang can translate it
 * (dynamically inserted text is not re-walked - the Phase 3 limitation) and so
 * the panel always says what the photo IS: a reference from iNaturalist, not a
 * frame from this camera. Deliberately NOT given the --vrot transform that
 * .live and the gallery thumbs carry: rotation corrects THIS camera's mounting,
 * and applying it to someone else's photo would just tilt it. */
".livref{position:absolute;right:8px;top:50%;transform:translateY(-50%);z-index:3;"
"display:none;width:108px;background:rgba(16,22,18,.82);color:#eafaef;"
"padding:6px;border-radius:8px;box-shadow:0 1px 4px rgba(0,0,0,.45);"
"pointer-events:auto;text-align:center}"
".livref.on{display:block}"
".livref .rfh{font-size:.55rem;letter-spacing:.04em;text-transform:uppercase;"
"opacity:.55;font-weight:600;margin-bottom:4px;line-height:1.15}"
".livref a{display:block;text-decoration:none;color:inherit;cursor:pointer}"
/* The name block is a BUTTON (opens the species panel, v2.94) while the
 * thumbnail stays an <a> to iNat's medium copy - splitting them keeps the
 * gesture that already existed. Strip the browser's button chrome, or a native
 * border and centred system font land inside a 108 px card. */
".livref .rfi{display:block;width:100%;background:none;border:0;padding:0;margin:0;"
"color:inherit;font:inherit;text-align:center;cursor:pointer}"
".livref .rfi:hover .rfn{text-decoration:underline}"
".livref img{width:100%;aspect-ratio:1/1;object-fit:cover;border-radius:5px;"
"display:block;background:#000}"
".livref .rfn{font-size:.74rem;font-weight:700;line-height:1.2;margin-top:4px;"
"overflow:hidden;text-overflow:ellipsis}"
".livref .rfl{font-size:.62rem;font-style:italic;opacity:.75;line-height:1.15}"
".livref .rfc{font-size:.63rem;color:#a8d8bb;font-weight:600;line-height:1.3}"
/* CC BY-NC and friends REQUIRE the credit to be shown, so this line is not
 * optional decoration - clamp it, never drop it. */
".livref .rfa{font-size:.52rem;opacity:.5;line-height:1.12;margin-top:3px;"
"overflow:hidden;display:-webkit-box;-webkit-line-clamp:3;-webkit-box-orient:vertical}"
".livref a:hover .rfn{text-decoration:underline}"
/* Minimize (v2.92): the card sits over the right of the frame, so it has to be
 * possible to get it out of the way without losing it. Collapsed it becomes
 * just its own toggle button, still anchored right, so restoring is one click.
 * The choice persists in localStorage - a per-browser view preference, not
 * device state, so it does NOT belong in NVS and must not follow the box to
 * another viewer. */
".livref .rfx{position:absolute;top:2px;right:2px;z-index:4;"
"background:rgba(0,0,0,.45);color:#eafaef;border:0;border-radius:4px;"
"font-size:.72rem;line-height:1;padding:2px 5px;cursor:pointer;"
"font-family:inherit;opacity:.75}"
".livref .rfx:hover{background:rgba(0,0,0,.75);opacity:1}"
".livref.min{width:auto;padding:3px}"
".livref.min .rfh,.livref.min .rfbody{display:none}"
".livref.min .rfx{position:static;font-size:1rem;padding:3px 6px;background:none}"
"@media(max-width:560px){.livref{width:74px;padding:4px}"
".livref .rfh{font-size:.5rem}.livref .rfn{font-size:.63rem}"
".livref .rfl,.livref .rfc{font-size:.55rem}.livref .rfa{-webkit-line-clamp:2}}"
".pausebadge{position:absolute;top:8px;right:8px;z-index:3;display:none;"
"align-items:center;gap:6px;background:rgba(180,140,40,.92);color:#1a1205;"
"font-size:.72rem;font-weight:700;letter-spacing:.05em;padding:4px 9px;"
"border-radius:4px}"
/* SD-write-failure banner: full-width red bar across the top of the live frame,
 * unmissable — a wedged card silently drops captures (FSD v2.14). */
".sdbadge{position:absolute;top:0;left:0;right:0;z-index:5;display:none;"
"background:rgba(200,40,40,.96);color:#fff;font-size:.74rem;font-weight:700;"
"text-align:center;padding:5px 8px;letter-spacing:.03em}"
".sdbadge.on{display:block}"
".livemsg{position:absolute;inset:0;z-index:4;display:none;flex-direction:column;"
"align-items:center;justify-content:center;gap:10px;text-align:center;padding:18px;"
"background:rgba(10,20,14,.9);color:#dfe8e2;font-size:.95rem}"
".livemsg.on{display:flex}"
".livemsg .lms{font-size:.8rem;color:#9fb0a6;max-width:280px}"
".livemsg button{background:#2f6f45;color:#eaf6ee;border:none;border-radius:6px;"
"padding:6px 16px;font-size:.85rem;cursor:pointer}"
".pausebadge.on{display:inline-flex}"
/* Post-event cool-down countdown (v2.57): top-right, cool blue-grey to read as a
 * neutral 'resting' state, distinct from the red/yellow activity lamps. Shown
 * only while cooldownS>0; detection is on during cool-down (not quarantine), so
 * it doesn't collide with the pausebadge in practice. */
".cdbadge{position:absolute;top:8px;right:8px;z-index:3;display:none;"
"align-items:center;gap:6px;background:rgba(60,78,96,.92);color:#dce7f0;"
"font-size:.72rem;font-weight:700;letter-spacing:.05em;padding:4px 9px;"
"border-radius:4px}"
".cdbadge.on{display:inline-flex}"
/* Classification backlog (v3.18): bottom-left, the corner the activity lamps
 * (top-left) and the pause/cool-down badges (top-right) leave free. Shown only
 * while work is actually waiting, so an idle box is unchanged; turns amber as
 * the queue approaches full, which is the point at which events start being
 * dropped after the 15 s enqueue wait. */
".qbadge{position:absolute;bottom:8px;left:8px;z-index:3;display:none;"
"align-items:center;gap:6px;background:rgba(60,78,96,.92);color:#dce7f0;"
"font-size:.72rem;font-weight:700;letter-spacing:.05em;padding:4px 9px;"
"border-radius:4px}"
".qbadge.on{display:inline-flex}"
".qbadge.warn{background:rgba(138,109,63,.95);color:#fff3dc}"
/* Stale-interface banner (v3.22). The UI is one page carrying its own script,
 * so a cached copy runs an OLD release's JavaScript while the live data it
 * renders is current — a new control silently does nothing and every
 * device-side check passes. The page now knows the build it was served from and
 * says so when the device has moved on, instead of leaving it to be diagnosed
 * as a broken feature (which is how it was found, twice). */
".uivb{position:fixed;left:0;right:0;top:0;z-index:70;display:none;"
"background:#8a6d3f;color:#fff3dc;font-size:.78rem;line-height:1.35;"
"padding:8px 12px;text-align:center;box-shadow:0 2px 8px rgba(0,0,0,.4)}"
".uivb.on{display:block}"
".uivb button{margin-left:10px;font-family:inherit;font-size:.74rem;padding:3px 10px;"
"border:0;border-radius:4px;background:#fff3dc;color:#3a2d12;cursor:pointer;font-weight:700}"
/* Visit viewer (v3.19): one event is a BURST of frames, and showing only the
 * trigger frame hid the rest. The selected frame fills the space; the visit's
 * other frames sit below as large thumbnails, big enough to judge a bird in. */
".evov{position:fixed;inset:0;z-index:60;background:rgba(8,14,10,.95);display:none;"
"flex-direction:column;align-items:center;padding:12px;box-sizing:border-box}"
".evov.on{display:flex}"
".evtop{width:100%;display:flex;align-items:center;gap:10px;color:#dce7f0;"
"font-size:.82rem;flex:0 0 auto;padding-bottom:6px}"
".evtop .evsp{font-weight:700}"
".evtop .evcap{opacity:.55;font-size:.7rem}"
".evx{margin-left:auto;background:rgba(0,0,0,.5);color:#eafaef;border:0;"
"border-radius:4px;font-size:1.1rem;line-height:1;padding:5px 10px;cursor:pointer;"
"font-family:inherit}"
".evx:hover{background:rgba(0,0,0,.8)}"
".evbigw{flex:1 1 auto;min-height:0;width:100%;display:flex;align-items:center;"
"justify-content:center}"
".evbig{max-width:100%;max-height:100%;object-fit:contain;border-radius:6px}"
".evstrip{flex:0 0 auto;width:100%;display:flex;gap:8px;overflow-x:auto;padding:10px 0 2px}"
".bvsp{margin:10px 0;padding-bottom:8px;border-bottom:1px solid #2a4d34}"
".bvrow{display:flex;gap:10px;overflow-x:auto;padding:6px 0}"
".bvrow img{width:180px;height:auto;border-radius:6px;display:block}"
".bvcap{font-size:.78rem;color:#9ab;max-width:180px}"
".evth{flex:0 0 auto;width:160px;aspect-ratio:16/9;object-fit:cover;border-radius:5px;"
"cursor:pointer;opacity:.5;border:2px solid transparent;transition:opacity .12s}"
".evth:hover{opacity:.85}"
".evth.cur{opacity:1;border-color:#7fc98b}"
"@media(max-width:560px){.evth{width:108px}}"
"button.act.off{background:#8a6d3f}"
".zone{position:absolute;inset:0;z-index:4;display:none;"
"grid-template-columns:repeat(8,1fr);grid-template-rows:repeat(8,1fr)}"
".zone.on{display:grid}"
".zcell{border:1px solid rgba(255,255,255,.28);cursor:pointer}"
".zcell.off{background:rgba(200,40,40,.5)}"
".zcell.inz{background:rgba(80,210,110,.10)}"
".motgrid{position:absolute;inset:0;z-index:2;display:grid;pointer-events:none;"   /* live trigger-cell overlay */
"grid-template-columns:repeat(8,1fr);grid-template-rows:repeat(8,1fr)}"
".mcell{}"
".mcell.hit{background:rgba(255,47,47,.38);outline:1.5px solid rgba(255,90,90,.95);outline-offset:-1.5px}"
".zbar{margin-top:8px;display:none;flex-wrap:wrap;gap:6px;align-items:center}"
".zbar.on{display:flex}"
".sts{font-size:.78rem;color:#9ab;margin-top:8px}"
"a{color:#8fd39b}"
"button.act{padding:8px 16px;border:none;border-radius:5px;background:#3f8a4f;"
"color:#fff;cursor:pointer;font-size:.85rem;margin:8px 8px 0 0}"
"select{background:#1e3826;color:#eee;border:1px solid #444;border-radius:5px;"
"padding:7px;font-size:.85rem}"
".gbar{display:flex;flex-wrap:wrap;gap:10px;align-items:center;margin-bottom:10px}"
/* Action buttons in a responsive grid so every one is the same size and they
 * wrap into tidy rows instead of shrinking to their text on a narrow window. */
".gacts{display:grid;grid-template-columns:repeat(auto-fill,minmax(160px,1fr));gap:8px;margin-bottom:12px}"
".gacts button.act{width:100%;margin:0;white-space:nowrap;text-align:center}"
/* Tally as an aligned label/value table instead of a run-on wrapped sentence. */
".gtally{margin:0 0 12px}"
".gtallytab{border-collapse:collapse;font-size:.8rem}"
".gtallytab td{padding:1px 0}"
".gtallytab .gtl{color:#9ab;padding-right:16px}"
".gtallytab .gtv{text-align:right;color:#cfe;font-weight:600;font-variant-numeric:tabular-nums}"
".gthint{font-size:.74rem;color:#9ab;margin-top:6px;max-width:32rem}"
".gprog{display:flex;align-items:center;gap:10px;margin:0 0 12px}"
".gprogbar{flex:1;max-width:340px;height:12px;background:#12261a;border:1px solid #2a4d34;border-radius:6px;overflow:hidden}"
".gprogfill{height:100%;width:0;background:#3f8a4f;transition:width .12s linear}"
".gprogtxt{font-size:.82rem;color:#7fc98b;white-space:nowrap}"
".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(220px,1fr));gap:10px}"
".gitem{background:#1e3826;border-radius:8px;overflow:hidden;position:relative}"
/* Thumbnail geometry lives with the view-transform rules further up (v2.83):
 * the 16:9 box is on .gitem>a and the image is absolutely positioned inside it
 * so it can be rotated/mirrored without disturbing the grid. */
".gitem.sel{outline:3px solid #7fc98b;outline-offset:-3px}"
".glabel{position:absolute;top:6px;left:6px;background:rgba(20,40,28,.82);color:#7fc98b;"
"font-size:.66rem;padding:2px 6px;border-radius:4px;max-width:82%;white-space:nowrap;"
"overflow:hidden;text-overflow:ellipsis}"
".gchk{position:absolute;top:6px;right:6px;width:20px;height:20px;cursor:pointer;z-index:2}"
".gmeta{display:flex;justify-content:space-between;align-items:center;"
"padding:6px 8px;font-size:.72rem;color:#9ab}"
".gmeta button{background:none;border:none;color:#e77;cursor:pointer;font-size:.9rem}"
".gmeta .gidbtn{color:#7fc98b}"
".gid{padding:0 8px 7px;font-size:.72rem;color:#cde;line-height:1.35}"
".gid .gidt{display:block;color:#9ab;font-size:.66rem}"
".glabel.gconf{background:rgba(30,70,40,.92);color:#8fe0a0;font-weight:600}"
".glabel.gcls{background:rgba(74,62,22,.9);color:#e8d494}"   /* model-classified, unconfirmed */
".glabel.gunc{background:rgba(44,46,52,.82);color:#9aa6b0}"  /* unclassified */
".glabel.gnb{background:rgba(64,42,42,.86);color:#d6a6a6}"   /* model says no bird (review) */
".glabel.gnbc{background:rgba(40,58,50,.9);color:#a6cbb6;font-weight:600}"  /* confirmed no-bird */
".glabel.goth{background:rgba(58,42,64,.9);color:#c6a6d6;font-weight:600}"  /* other/not-a-bird (hard negative) */
".glabel.gunk{background:rgba(58,52,40,.9);color:#d6c69a;font-weight:600}"  /* unknown/bad-bird (excluded) */
".glabel.gprop{background:rgba(44,46,52,.7);color:#8a9aa6;font-style:italic}"  /* propagated: inherits its visit's label, not independently classified */
"#grid.nbmode .gitem>a{pointer-events:none;cursor:default}"   /* dbl-click marks no-bird */
"#grid.nbmode .gitem{cursor:pointer}"
".gflt{background:#24402c;color:#cfe;border:1px solid #3a5a42;border-radius:5px;"
"padding:3px 6px;font-size:.8rem;margin:0}"
".grl{display:flex;gap:6px;padding:0 8px 8px}"
".grl .rlin{flex:1;min-width:0;padding:4px 6px;background:#12261a;border:1px solid #2a4d34;"
"color:#dfe;border-radius:4px;font-size:.74rem}"
".grl .rlok{background:#2f6b3f;border:none;color:#eafff0;border-radius:4px;padding:4px 10px;"
"cursor:pointer;font-size:.74rem}"
"h3.sh{color:#7fc98b;font-size:.9rem;margin:18px 0 6px}"
".srow{display:flex;align-items:center;gap:8px;font-size:.78rem;margin:3px 0}"
".srow .lbl{width:84px;color:#9ab;flex-shrink:0}"
".drow{display:flex;justify-content:space-between;gap:12px;font-size:.8rem;"
"padding:4px 0;border-bottom:1px solid #2a4d34}"
".drow span:first-child{color:#9ab}"
".ok{color:#7fc98b}.bad{color:#e77}"
".sbar{background:#3f8a4f;height:14px;border-radius:3px;min-width:2px}"
".hwrap{display:flex;align-items:flex-end;gap:2px;height:110px}"
".hcol{flex:1;display:flex;flex-direction:column;justify-content:flex-end;height:100%}"
".hfill{background:#3f8a4f;border-radius:2px 2px 0 0}"
".hlbl{font-size:.6rem;color:#9ab;text-align:center;margin-top:2px;height:12px}"
"table.st{border-collapse:collapse;font-size:.8rem;width:100%}"
"table.st th,table.st td{padding:5px 8px;text-align:left;border-bottom:1px solid #2a4d34}"
"table.st th{color:#7fc98b;font-size:.72rem;text-transform:uppercase}"
"table.st tr:hover td{background:#1e3826}"
".fpb{font-size:.62rem;background:#5a3030;color:#e0a0a0;padding:1px 5px;border-radius:3px;"
"text-transform:uppercase;vertical-align:middle}"
/* Sortable species-table headers (v2.79). The arrow lives in its own span so
 * each header's text node stays exactly "Species"/"Visits"/... and remains
 * matchable by applyLang's exact-match walker. */
".sth{cursor:pointer;user-select:none;white-space:nowrap}"
".sth:hover{color:#cfe}"
".sa{font-size:.6rem;margin-left:3px;color:#8cf}"
".wl{display:block;margin:10px 0 4px;font-size:.85rem}"
".wi{width:100%;max-width:280px;padding:8px;background:#1e3826;border:1px solid #444;"
"border-radius:5px;color:#eee}"
".wr{font-size:.88rem;margin-right:18px}"
".wnet{background:#2a4d34;border-radius:5px;padding:8px 12px;margin-bottom:4px;max-width:320px;"
"cursor:pointer;display:flex;justify-content:space-between;align-items:center;font-size:.85rem}"
".wnet:hover{background:#356343}"
/* Per-setting info popup (v2.65): the small circled-i next to each Settings
 * label opens one shared modal (description / default / alternatives) filled
 * from the SINFO table in the JS — the long always-visible help paragraphs
 * moved in there. */
".inf{display:inline-block;width:15px;height:15px;line-height:14px;text-align:center;"
"border:1px solid #7fc98b;border-radius:50%;color:#7fc98b;font-size:.68rem;font-weight:700;"
"cursor:pointer;margin-left:6px;user-select:none;flex-shrink:0}"
".inf:hover{background:#7fc98b;color:#132a1c}"
/* The settings-info modal and the species-info panel (v2.94) share their frame,
 * so the shared rules carry both selectors rather than being duplicated - the
 * whole stylesheet is C string literals, and a duplicated block is both flash
 * bytes and a second thing to keep in sync. They are separate INSTANCES though
 * (spop is not ipop): they open from different tabs, have different lifetimes,
 * and sInfo writes ipT/ipD/ipDef/ipAlt by id. */
".ipop,.spop{position:fixed;inset:0;z-index:60;display:none;background:rgba(0,0,0,.55);"
"align-items:center;justify-content:center;padding:16px}"
".ipbox,.spbox{background:#1e3826;border:1px solid #3f8a4f;border-radius:8px;max-width:460px;"
"width:100%;max-height:80vh;overflow-y:auto;padding:14px 16px;font-size:.82rem;"
"line-height:1.45;color:#dde}"
".ipbox h4,.spbox h4{color:#7fc98b;margin:0 0 8px;font-size:.92rem}"
".ipx,.spx{float:right;cursor:pointer;color:#9ab;font-size:1.05rem;line-height:1;padding:2px 4px}"
".ipx:hover,.spx:hover{color:#fff}"
".iprow,.sprow{margin-top:9px;border-top:1px solid #2a4d34;padding-top:7px}"
".iprow b,.sprow b{color:#7fc98b}"
/* Species-info panel (v2.94). The photo frame is a fixed 4:3 box so stepping
 * through photos of different aspect ratios does not make the modal jump. */
".spbox h4{margin-bottom:2px}"
/* The Year statistics card is the Live reference card, placed at the top of the
 * view: same card, same size. It is in normal flow there, not over the frame. */
".livref.bvref{position:relative;top:auto;right:auto;transform:none;flex-shrink:0;margin:0}"
/* The Year card sits to the left of the two best-visit photos. Hidden, it takes
 * no room, so the photos then use the full width. */
".bvrow{display:flex;align-items:flex-start;gap:12px}"
".bvrow #bvList{flex:1;min-width:0}"
/* On a narrow window there is no room for the card beside the photos, so the
 * card goes above them and the photos take the full width. */
"@media(max-width:560px){.bvrow{flex-direction:column}"
".bvrow .livref{margin-bottom:10px}.bvrow #bvList{flex:none;width:100%}}"
".spsub{font-size:.78rem;opacity:.82;margin-bottom:10px}"
".spsub i{font-style:italic}"
".spsub .spcf{color:#a8d8bb;font-weight:700;margin-left:5px}"
".spph{position:relative;background:#0d1a12;border-radius:6px;overflow:hidden;"
"aspect-ratio:4/3;display:flex;align-items:center;justify-content:center}"
".spph a{display:block;width:100%;height:100%}"
".spph img{width:100%;height:100%;object-fit:contain;display:block}"
".spnav{position:absolute;top:50%;transform:translateY(-50%);z-index:2;"
"background:rgba(0,0,0,.5);color:#eafaef;border:0;border-radius:4px;cursor:pointer;"
"font-size:1.3rem;line-height:1;padding:8px 10px;font-family:inherit;opacity:.7}"
".spnav:hover{background:rgba(0,0,0,.8);opacity:1}"
".spprev{left:4px}.spnext{right:4px}"
".spdots{display:flex;flex-wrap:wrap;gap:5px;align-items:center;margin-top:7px}"
".spdot{width:8px;height:8px;border-radius:50%;background:#2a4d34;cursor:pointer;"
"border:1px solid #3f8a4f;flex:0 0 auto}"
".spdot.on{background:#7fc98b;border-color:#7fc98b}"
".spn{margin-left:auto;font-size:.68rem;opacity:.6}"
/* CC BY-NC and friends REQUIRE the credit, and it belongs to the photo CURRENTLY
 * shown - it is re-rendered on every step, never left over from the last one. */
".spcred{font-size:.63rem;opacity:.55;line-height:1.2;margin-top:5px}"
".spsum{margin-top:4px;font-size:.79rem;line-height:1.5;max-height:9.5em;overflow-y:auto}"
".spsumh{margin-top:11px;font-size:.6rem;letter-spacing:.04em;text-transform:uppercase;"
"opacity:.5;font-weight:600}"
".spbtns{display:flex;gap:8px;margin-top:13px;flex-wrap:wrap}"
".spbtn{flex:1 1 auto;text-align:center;text-decoration:none;background:#2a4d34;"
"color:#cfe9d6;border:1px solid #3f8a4f;border-radius:6px;padding:7px 10px;"
"font-size:.75rem;font-weight:600;white-space:nowrap}"
".spbtn:hover{background:#3f8a4f;color:#fff}"
"@media(max-width:560px){.spnav{font-size:1.1rem;padding:6px 8px}"
".spsum{max-height:12em}}"
"</style></head><body>"
"<div class='uivb' id='uivb'></div>"
"<div class='hdr'><h1><img class='logo' src='" BIRD_LOGO "' alt=''> " FIRMWARE_NAME "</h1>"
"<span class='v'>v" FIRMWARE_VERSION " &middot; <span id='hip'></span>"
/* Filled from /api/status by updShow() when a newer GitHub release exists. */
"<a id='updN' class='updn' href='#otap' onclick='return goOta()' style='display:none'></a></span></div>"
"<div class='tabs'>"
"<button class='tab on' onclick='show(\"livep\",this)'>Live</button>"
"<button class='tab' onclick='show(\"galleryp\",this)'>Gallery</button>"
"<div class='tabdd' id='tabStats'>"
"<button class='tab' id='tabStatsBtn' onclick='tabMenu(event)'>Stats &#9662;</button>"
"<div class='tabdd-menu'>"
"<button onclick='statsPick(\"a\",event)'>Day statistics</button>"
"<button onclick='statsPick(\"b\",event)'>Year statistics</button>"
"</div></div>"
"<div class='tabdd' id='tabSet'>"
"<button class='tab' id='tabSetBtn' onclick='tabMenuSet(event)'>Settings &#9662;</button>"
"<div class='tabdd-menu'>"
"<button onclick='setPick(\"basic\",event)'>Settings</button>"
"<button onclick='setPick(\"adv\",event)'>Advanced settings</button>"
"</div></div>"
"<button class='tab' onclick='show(\"maintp\",this)'>Maint</button>"
"<button class='tab' onclick='show(\"dbgp\",this)'>Debug</button>"
"<button class='tab' onclick='show(\"wifip\",this)'>WiFi</button>"
"<button class='tab' id='tabOta' onclick='show(\"otap\",this)'>OTA Update</button>"
"</div>"
"<div id='livep' class='pane on'>"
"<div class='rotbar'><label class='sts' style='margin:0'>Rotation</label>"
"<select id='lvRot' style='min-width:9em' onchange='lvRotCommit()'>"
ROT_OPTIONS
"</select>"
/* The turn buttons stay: they step through the same four values, which is how
 * you actually correct a sideways mount without opening the dropdown. */
"<button class='act' style='margin:0;padding:2px 7px' title='rotate 90&deg; left'"
" onclick='lvRotStep(-90)'>&#8634;</button>"
"<button class='act' style='margin:0;padding:2px 7px' title='rotate 90&deg; right'"
" onclick='lvRotStep(90)'>&#8635;</button>"
"<label class='sts' style='margin:0'><input type='checkbox' id='lvMirH'"
" onchange='lvRotCommit()'> Mirror &#8596;</label>"
"<label class='sts' style='margin:0'><input type='checkbox' id='lvMirV'"
" onchange='lvRotCommit()'> Mirror &#8597;</label>"
/* Stream rate (v3.88): caps the frames sent, to test how much heat it saves. */
"<label class='sts' style='margin:0'>Stream rate <select id='lvFps' onchange='lvFpsCommit()'>"
"<option value='0'>Full</option><option value='2'>Medium (2 fps)</option>"
"<option value='1'>Low (1 fps)</option></select></label>"
"</div>"
"<div class='liveWrap' id='liveWrap'>"
"<div class='detbadge' id='detbadge'><span class='dot'></span>DETECTING</div>"
"<div class='clsbadge' id='clsbadge'><span class='dot'></span>CLASSIFYING</div>"
"<div class='fbbadge' id='fbbadge'><span class='dot'></span>FASTBIRD CHECK</div>"
"<div class='pausebadge' id='pausebadge'>&#9208; DETECTION OFF</div>"
"<div class='cdbadge' id='cdbadge'></div>"
"<div class='qbadge' id='qbadge'></div>"
"<img class='live' id='live' src='/stream' alt='live stream'"
" onerror='liveErr()' onload='liveOk()'>"
"<div class='livemsg' id='livemsg'></div>"
"<div class='zone' id='zone'></div>"
"<div class='motgrid' id='motgrid'></div>"
"<div class='livesp' id='livesp'></div>"
"<div class='livesp' id='livesp2'></div>"
"<div class='livref' id='livref'>"
"<button class='rfx' id='rfx' onclick='refToggle()'>&times;</button>"
"<div class='rfh'>iNaturalist reference</div>"
"<div class='rfbody' id='livrefb'></div>"
"</div>"
"<div class='sdbadge' id='sdbadge'>&#9888; SD WRITE FAILING &mdash; captures are not being saved</div>"
"</div>"
"<div class='sts' id='sts'></div>"
"<div class='sts' id='tmpl' style='margin-top:2px'></div>"
"<button class='act' onclick='snap()'>&#128247; Snapshot to SD</button>"
"<button class='act' id='detBtn' data-on='1' onclick='detToggle()'>&#9208; Disable detection</button>"
"<button class='act' id='zoneBtn' onclick='zoneEdit(true)'>&#9638; Edit detection zone</button>"
"<p class='sts' style='margin-top:2px'>Pauses motion detection for maintenance "
"(no visit events fire). The live view and snapshots keep working. Detection "
"re-enables automatically on reboot.</p>"
"<div class='zbar' id='zbar'>"
"<span class='sts' style='margin:0'>Tap cells to include (green) / exclude (red) "
"from motion detection. Excluded cells are ignored, so a swaying branch or busy "
"background won't trigger captures.</span>"
"<button class='act' style='margin:0' onclick='zoneAll(1)'>All on</button>"
"<button class='act' style='margin:0' onclick='zoneAll(0)'>All off</button>"
"<button class='act' style='margin:0;background:#3f8a4f' onclick='zoneSave()'>&#128190; Save zone</button>"
"<button class='act' style='margin:0;background:#555' onclick='zoneEdit(false)'>Cancel</button>"
"<span class='sts' id='zsts' style='margin:0;color:#7fc98b'></span>"
"</div>"
"</div>"
"<div id='galleryp' class='pane'>"
"<div class='gbar'><select id='day' onchange='loadDay()'></select>"
"<button class='act' style='margin:0' onclick='loadDays()'>&#8635; Refresh</button>"
"<span class='sts' style='margin:0 0 0 4px'>Show</span>"
"<select id='gfilter' class='gflt' onchange='setFilter(this.value)'>"
"<option value='all'>All</option>"
"<option value='cls'>Classified</option>"
"<option value='conf'>Confirmed (bird)</option>"
"<option value='nb'>No bird (review)</option>"
"<option value='cnb'>Confirmed no-bird</option>"
"<option value='oth'>Other (not a bird)</option>"
"<option value='unk'>Unknown / bad bird</option>"
"<option value='unc'>Unclassified</option>"
"<option value='near'>Near threshold</option></select>"
/* Species sub-filter: appears only in Confirmed-bird mode, lists the distinct
 * confirmed species present on the loaded day so you can narrow to just one. */
"<select id='gspecf' class='gflt' style='display:none;margin-left:6px' onchange='applyFilter()'></select>"
"<span class='sts' id='gselc' style='margin:0;color:#7fc98b'></span></div>"
"<div class='gacts'>"
"<button class='act' onclick='gSelAll()'>&#9745; Select all</button>"
"<button class='act' style='background:#3f8a4f' onclick='gConfirmSel()'>&#10004; Confirm selected</button>"
"<button class='act' style='background:#3f6a8a' onclick='gSpecToggle()'>&#128278; Set species&#9662;</button>"
"<button class='act' onclick='gDelSel()'>&#10060; Delete selected</button>"
"<button class='act' onclick='gRecheck()'>&#128269; Recheck (day)</button>"
"<button class='act' onclick='gRecheckSel()'>&#128269; Recheck selected</button>"
"</div>"
"<div class='gbar' id='gspecbar' style='display:none'>"
"<span class='sts' style='margin:0'>Set species on selected:</span>"
"<input list='speclist' id='gspecin' class='rlin' placeholder='species&hellip;'>"
"<button class='act' style='margin:0;background:#3f6a8a' onclick='gSpecApply()'>Apply</button>"
"<button class='act' style='margin:0;background:#555' onclick='gSpecToggle()'>Cancel</button>"
"<span class='sts' id='gspecsts' style='margin:0'></span></div>"
"<div class='gprog' id='gprog' style='display:none'>"
"<div class='gprogbar'><div class='gprogfill' id='gprogfill'></div></div>"
"<span class='gprogtxt' id='gprogtxt'></span></div>"
"<div class='gtally' id='gsts'></div>"
"<div class='grid' id='grid'></div>"
"<datalist id='speclist'></datalist>"
"</div>"
"<div id='statsp' class='pane'>"
/* Two views on one tab, picked from the Stats menu in the top bar: the per-day
 * and per-species view (stA), and the best visits per species by calendar year
 * (stB, below). */
"<div id='stA'>"
/* Day picker (v2.69): first option "Today" (value '', server resolves the
 * date, honouring the ~1970 clock guard), then every capture day from
 * /api/days. Changing it switches to (that) day scope. */
"<div class='gacts' style='margin-bottom:12px'>"
"<select id='sDay' onchange='setStatScope(\"day\")'>"
"<option value=''>Today</option></select>"
"<button class='act' id='stgAll' style='opacity:.5' onclick='setStatScope(\"all\")'>All time</button>"
"<button class='act' onclick='loadStats()'>&#8635; Refresh statistics</button>"
"</div>"
"<h3 class='sh' style='margin-top:0'>Visits per day</h3><div id='sDaily'></div>"
"<h3 class='sh'>Activity by hour of day</h3><div class='hwrap' id='sHourly'></div>"
"<h3 class='sh'>Species</h3><table class='st' id='sSpecies'></table>"
"<div class='sts' id='sTotal'></div>"
"<div id='sImgs'></div>"
"</div>"
"<div id='stB' style='display:none'>"
"<h3 class='sh' style='margin-top:0'>Best visits per species</h3>"
"<div class='bvbar'><label>Year <select id='bvYear' onchange='bvLoad()'></select></label></div>"
"<table class='st' id='bvTable'></table>"
"<div class='sts' id='bvTotal'></div>"
"<div class='bvrow'>"
"<div class='livref bvref' id='yrref'>"
"<button class='rfx' id='yrfx' onclick='refToggle(1)'>&times;</button>"
"<div class='rfh'>iNaturalist reference</div>"
"<div class='rfbody' id='yrrefb'></div>"
"</div>"
"<div id='bvList'></div>"
"</div>"
"</div>"
"</div>"
"<div id='setp' class='pane'>"
"<div id='advWarn' class='sts' style='display:none;color:#e0a030;margin-bottom:8px'>"
"Advanced settings change how the box detects and identifies birds. Wrong values can stop detection or identification. Leave them at their defaults unless you know why you are changing them.</div>"
"<h3 class='sh' style='margin-top:0'>Placement<span class='inf' onclick='sInfo(\"mode\")'>i</span></h3>"
"<label class='wr'><input type='radio' name='pmode' value='nestbox' id='stNest'> Nest box</label>"
"<label class='wr'><input type='radio' name='pmode' value='feeder' id='stFeed'> Feeder</label>"
"<h3 class='sh'>Motion &amp; Capture</h3>"
"<label class='wl'>Motion sensitivity: <b id='stSensV'></b><span class='inf' onclick='sInfo(\"sens\")'>i</span></label>"
"<input type='range' min='0' max='100' id='stSens' style='width:100%;max-width:280px'"
" oninput='stSensShow()'>"
"<div class='adv' style='display:none'>"
"<label class='wl'>Camera mount distance<span class='inf' onclick='sInfo(\"mount\")'>i</span></label>"
"<select class='wi' id='stMount'>"
"<option value='0'>Close &ndash; bird fills much of the frame</option>"
"<option value='1'>Medium</option>"
"<option value='2'>Distant &ndash; bird is small in the frame</option></select>"
"<label class='wl'>Frames per event (1&ndash;10)<span class='inf' onclick='sInfo(\"ccnt\")'>i</span></label>"
"<input class='wi' type='number' min='1' max='10' id='stCcnt'>"
"<label class='wl'>Frame interval (ms)<span class='inf' onclick='sInfo(\"civl\")'>i</span></label>"
"<input class='wi' type='number' min='250' max='10000' step='250' id='stCivl'>"
"</div>"
"<label class='wl'>Cool-down between events (s)<span class='inf' onclick='sInfo(\"cool\")'>i</span></label>"
"<input class='wi' type='number' min='1' max='600' id='stCool'>"
"<div class='adv' style='display:none'>"
"<label class='wl'>Detection quarantine after boot (s)<span class='inf' onclick='sInfo(\"qtn\")'>i</span></label>"
"<input class='wi' type='number' min='0' max='3600' id='stQtn'>"
"<label class='wl'><input type='checkbox' id='stZoom'> Zoom species ID to the motion area<span class='inf' onclick='sInfo(\"dzoom\")'>i</span></label>"
"<label class='wl'><input type='checkbox' id='stFshut'> Reduce motion blur (fast shutter)<span class='inf' onclick='sInfo(\"fshut\")'>i</span></label>"
"</div>"
"<div class='adv' style='display:none'>"
"<h3 class='sh'>Species Identification</h3>"
"<label class='wl'>Confidence threshold (%)<span class='inf' onclick='sInfo(\"conf\")'>i</span></label>"
"<input class='wi' type='number' min='15' max='95' id='stConf'>"
"<label class='wl'>Species set<span class='inf' onclick='sInfo(\"rfilt\")'>i</span></label>"
"<select class='wi' id='stRfilt'>"
"<option value='0'>All species (no region filter)</option>"
"<option value='1'>Norway only</option></select>"
"</div>"
"<h3 class='sh'>iNaturalist online ID (primary, free)</h3>"
"<label class='wl'><input type='checkbox' id='stInatCv'> Identify new birds with iNaturalist first<span class='inf' onclick='sInfo(\"inatcv\")'>i</span></label>"
"<label class='wl'>iNaturalist username<span class='inf' onclick='sInfo(\"iuser\")'>i</span></label>"
"<input class='wi' type='text' id='stIuser' autocomplete='off' placeholder='(not set)'>"
"<label class='wl'>Password</label>"
"<input class='wi' type='password' id='stIpass' autocomplete='new-password' placeholder='(not set)'>"
"<p class='sts' style='margin-top:2px'><b>Security:</b> the password is stored on the device in plain "
"text (a flash dump would reveal it) and is never shown back or exported.</p>"
"<div class='adv' style='display:none'>"
"<label class='wl'>Location (nearest capital)<span class='inf' onclick='sInfo(\"loc\")'>i</span></label>"
"<select class='wi' id='stLoc'></select>"
"</div>"
"<button class='act' style='margin-left:0' id='stInatTest' onclick='inatTest()'>&#128268; Test token</button>"
"<div class='adv' style='display:none'>"
"<button class='act' style='margin-left:0' id='stInatRefresh' onclick='inatRefresh()'>&#128260; Refresh token now</button>"
"</div>"
"<button class='act' style='margin-left:0' id='stInatLogin' onclick='inatLogin()'>&#128273; Log in now</button>"
"<div class='adv' style='display:none'>"
"<button class='act' style='display:none' id='stIkeyClr' onclick='ikeyClear()'>&#128465; Forget token</button>"
"</div>"
"<div class='sts' id='stInatSts' style='margin-top:4px'></div>"
"<div class='adv' style='display:none'>"
"<p class='sts' style='margin-top:10px'><b>Advanced &mdash; manual fallback.</b> Only needed if the "
"automatic login stops working.</p>"
"<label class='wl'>Session cookie (mints tokens for weeks)<span class='inf' onclick='sInfo(\"isess\")'>i</span></label>"
"<input class='wi' type='password' id='stIsess' autocomplete='off' placeholder='(not set)'>"
"<label class='wl'>iNaturalist API token (JWT, ~24 h)<span class='inf' onclick='sInfo(\"ikey\")'>i</span></label>"
"<input class='wi' type='password' id='stIkey' autocomplete='off' placeholder='(not set)'>"
"</div>"
"<div class='adv' style='display:none'>"
"<h3 class='sh'>Cloud Identification (secondary classifier)</h3>"
"<p class='sts' style='margin-top:2px'>Escalates the events iNaturalist could not identify to a paid "
"cloud vision model. <b>Costs money</b> against your own API key, and <b>photos leave the device</b> "
"while a provider is selected &mdash; leave Off unless you are actively gathering labels.</p>"
"<label class='wl'>Active provider<span class='inf' onclick='sInfo(\"cprov\")'>i</span></label>"
"<select class='wi' id='stCloud'>"
"<option value='0'>Off &mdash; iNaturalist only</option>"
"<option value='1'>Anthropic Claude (Opus 4.8)</option>"
"<option value='2'>Google Gemini (2.5 Flash)</option>"
"</select>"
"<label class='wl'>Anthropic API key<span class='inf' onclick='sInfo(\"ckey\")'>i</span></label>"
"<input class='wi' type='password' id='stCkey' autocomplete='off' placeholder='(not set)'>"
"<button class='act' style='margin-left:0' id='stCldTest' "
"onclick='cldTest(1)'>&#128268; Test Claude</button>"
"<button class='act' style='display:none' id='stCkeyClr' "
"onclick='ckeyClear(1)'>&#128465; Forget Claude key</button>"
"<div class='sts' id='stCldSts' style='margin-top:4px'></div>"
"<label class='wl'>Google Gemini API key<span class='inf' onclick='sInfo(\"gkey\")'>i</span></label>"
"<input class='wi' type='password' id='stGkey' autocomplete='off' placeholder='(not set)'>"
"<label class='wl'>Gemini model<span class='inf' onclick='sInfo(\"gmodel\")'>i</span></label>"
"<input class='wi' type='text' id='stGmodel' autocomplete='off' spellcheck='false' "
"placeholder='gemini-flash-lite-latest (default)'>"
"<button class='act' style='margin-left:0' id='stGemTest' "
"onclick='cldTest(2)'>&#128268; Test Gemini</button>"
"<button class='act' style='display:none' id='stGkeyClr' "
"onclick='ckeyClear(2)'>&#128465; Forget Gemini key</button>"
"<div class='sts' id='stGemSts' style='margin-top:4px'></div>"
"</div>"
/* The "Periodic iNat re-scan" section that lived here is gone (v2.65): its
 * inat_periodic_* settings lost their consumer in the 0.74.0 iNat-only pivot
 * (the on-SD model batch), so the toggle had been doing nothing. The settings
 * themselves are gone too as of v2.91 — an old export file's inat=/inatv= is
 * now ignored on restore rather than stored. */
"<label class='wl'>Language<span class='inf' onclick='sInfo(\"lang\")'>i</span></label>"
"<select class='wi' id='stLang'>"
"<option value='0'>English</option><option value='1'>Norsk (Norwegian)</option>"
"</select>"
"<div class='adv' style='display:none'>"
"<h3 class='sh'>Storage &amp; Stream</h3>"
"<label class='wl'>SD retention cap (%)<span class='inf' onclick='sInfo(\"cap\")'>i</span></label>"
"<input class='wi' type='number' min='50' max='95' id='stCap'>"
"<label class='wl'>Stream / capture JPEG quality<span class='inf' onclick='sInfo(\"qual\")'>i</span></label>"
"<select class='wi' id='stQual'>"
"<option value='8'>Best</option><option value='10'>High</option>"
"<option value='12'>Standard</option><option value='18'>Low</option>"
"<option value='25'>Lowest</option></select>"
"<label class='wl'>Resolution (needs reboot)<span class='inf' onclick='sInfo(\"res\")'>i</span></label>"
"<select class='wi' id='stRes'>"
"<option value='3'>HD 1280&times;720 &mdash; recommended (best motion)</option>"
"<option value='4'>SXGA 1280&times;1024 &mdash; +vertical detail, weaker motion</option>"
"<option value='5'>UXGA 1600&times;1200 &mdash; 2 MP full frame</option>"
"<option value='6'>QXGA 2048&times;1536 &mdash; 3 MP sensors only</option>"
"<option value='7'>QSXGA 2560&times;1920 &mdash; 5 MP sensors only</option>"
"</select>"
/* Options above the detected sensor's ceiling are removed by stApplyCaps(), so
 * an OV2640 box never sees the 3/5 MP entries it would only fail to boot at. */
"<p class='sts' id='stCamCaps' style='margin-top:2px;opacity:.75'></p>"
"<p class='sts' id='stResWarn' style='display:none;color:#e0a030;margin-top:2px'></p>"
"<label class='wl' id='stSharpL'>Sharpness<span class='inf' onclick='sInfo(\"sharp\")'>i</span></label>"
"<select class='wi' id='stSharp'>"
"<option value='-3'>-3 (softest)</option><option value='-2'>-2</option>"
"<option value='-1'>-1</option><option value='0'>0 (default)</option>"
"<option value='1'>+1</option><option value='2'>+2</option>"
"<option value='3'>+3 (crispest)</option></select>"
"<label class='wl' id='stDenL'>Denoise<span class='inf' onclick='sInfo(\"denoise\")'>i</span></label>"
"<select class='wi' id='stDen'>"
"<option value='0'>Off (default)</option><option value='2'>Light</option>"
"<option value='4'>Medium</option><option value='6'>Strong</option>"
"<option value='8'>Maximum</option></select>"
"<label class='wl' id='stFocusL'>Autofocus<span class='inf' onclick='sInfo(\"focus\")'>i</span></label>"
"<select class='wi' id='stFocus' onchange='stFocusChange()'>"
"<option value='0'>Off &mdash; fixed lens (default)</option>"
"<option value='1'>Continuous autofocus</option>"
"<option value='2'>Manual position</option></select>"
"<div id='stFocusManual' style='display:none;margin-top:6px'>"
"<label class='wl'>Focus position (0 = near, 1023 = far)</label>"
"<input class='wi' type='number' min='0' max='1023' id='stFocusPos'>"
"</div>"
"<button class='act' id='stFocusNow' style='margin-left:0;display:none'"
" onclick='focusNow()'>&#127919; Focus now</button>"
"<span class='sts' id='stFocusSts'></span>"
"<div id='faBlock' style='margin-top:12px;border-top:1px solid #444;padding-top:8px'>"
"<label class='wl'>Manual focus aid</label>"
"<p class='sts' style='margin:2px 0 6px'>Take a snapshot, drag a box over an edge that should be sharp, then turn the lens until the sharpness number peaks and the zoomed crop looks sharpest. The sensor has no split image, so this works on contrast.</p>"
"<button class='act' onclick='faSnap()' style='margin-left:0'>Take snapshot</button>"
"<div id='faWrap' style='position:relative;display:inline-block;max-width:100%;margin-top:6px;touch-action:none;user-select:none;cursor:crosshair' onpointerdown='faDown(event)' onpointermove='faMove(event)' onpointerup='faUp(event)'>"
"<img id='faLive' draggable='false' style='display:block;width:480px;max-width:100%;min-height:270px;background:#222' alt=''>"
"<div id='faBox' style='position:absolute;border:2px solid #e0a030;pointer-events:none;left:30%;top:30%;width:40%;height:40%'></div>"
"</div>"
"<div style='margin-top:8px'>"
"<img id='faCrop' style='display:block;image-rendering:pixelated;width:480px;max-width:100%;min-height:120px;background:#222;border:1px solid #888' alt=''>"
"<span class='sts' id='faScore'></span> "
"<button class='act' onclick='faReset()' style='margin-left:0'>Reset peak</button>"
"</div></div>"
"<label class='wl'>Contrast<span class='inf' onclick='sInfo(\"contrast\")'>i</span></label>"
"<select class='wi' id='stContrast'>"
"<option value='-2'>-2 (soft)</option><option value='-1'>-1</option>"
"<option value='0'>0 (default)</option><option value='1'>+1</option>"
"<option value='2'>+2 (punchy)</option></select>"
"<label class='wl'>Brightness (auto-exposure level)<span class='inf' onclick='sInfo(\"ae\")'>i</span></label>"
"<select class='wi' id='stAe'>"
"<option value='-2'>-2 (darker)</option><option value='-1'>-1</option>"
"<option value='0'>0 (default)</option><option value='1'>+1</option>"
"<option value='2'>+2 (brighter)</option></select>"
"<label class='wl'>Image rotation (correct mount vs. subject)<span class='inf' onclick='sInfo(\"rot\")'>i</span></label>"
"<select class='wi' id='stRot'>"
ROT_OPTIONS
"</select>"
"<label class='wl'><input type='checkbox' id='stMirH'> Mirror horizontally"
"<span class='inf' onclick='sInfo(\"mir\")'>i</span></label>"
"<label class='wl'><input type='checkbox' id='stMirV'> Mirror vertically</label>"
"</div>"
"<h3 class='sh'>System</h3>"
"<label class='wl'>Timezone<span class='inf' onclick='sInfo(\"tz\")'>i</span></label>"
"<select class='wi' id='stTz'>"
"<option value='CET-1CEST,M3.5.0,M10.5.0/3'>Central Europe (Oslo/Berlin)</option>"
"<option value='GMT0BST,M3.5.0/1,M10.5.0'>UK / Ireland</option>"
"<option value='EET-2EEST,M3.5.0/3,M10.5.0/4'>Eastern Europe (Helsinki)</option>"
"<option value='UTC0'>UTC</option>"
"<option value='EST5EDT,M3.2.0,M11.1.0'>US Eastern</option>"
"<option value='CST6CDT,M3.2.0,M11.1.0'>US Central</option>"
"<option value='MST7MDT,M3.2.0,M11.1.0'>US Mountain</option>"
"<option value='PST8PDT,M3.2.0,M11.1.0'>US Pacific</option>"
"</select>"
"<div class='adv' style='display:none'>"
"<label class='wl'>NTP server<span class='inf' onclick='sInfo(\"ntp\")'>i</span></label>"
"<select class='wi' id='stNtpSel' onchange='ntpSelChange()'>"
"<option value='pool.ntp.org'>pool.ntp.org (default)</option>"
"<option value='europe.pool.ntp.org'>Europe pool</option>"
"<option value='north-america.pool.ntp.org'>North America pool</option>"
"<option value='asia.pool.ntp.org'>Asia pool</option>"
"<option value='time.cloudflare.com'>time.cloudflare.com</option>"
"<option value='time.google.com'>time.google.com</option>"
"<option value='time.nist.gov'>time.nist.gov</option>"
"<option value='__custom'>Custom&hellip;</option>"
"</select>"
"<input class='wi' id='stNtpCustom' placeholder='ntp.example.com'"
" style='display:none;margin-top:6px'>"
"</div>"
"<div class='adv' style='display:none'>"
"<label class='wl'>Illuminator LED<span class='inf' onclick='sInfo(\"ir\")'>i</span></label>"
"<select class='wi' id='stIr'>"
"<option value='0'>Off (default)</option><option value='1'>Auto (on during dark hours)</option></select>"
"</div>"
/* ── System Monitoring (FSD §13) ─────────────────────────────────────────────
 * Own section under System, per operator request. Publishes the box's own
 * diagnostics to Home Assistant over MQTT; every control here is inert until
 * the checkbox is ticked and a broker is named. */
"<h3 class='sh'>System Monitoring</h3>"
"<p class='sts'>Publish this box&rsquo;s diagnostics (temperature, WiFi signal, "
"memory, storage, uptime, events) to Home Assistant over MQTT. Home Assistant "
"creates the sensors by itself &mdash; no YAML to write. Needs an MQTT broker "
"(the Mosquitto add-on) on your Home Assistant.</p>"
"<label class='wl'><input type='checkbox' id='stHaEn'> Send statistics to Home Assistant"
"<span class='inf' onclick='sInfo(\"ha\")'>i</span></label>"
"<label class='wl'>Broker IP or hostname</label>"
"<input class='wi' id='stHaHost' placeholder='192.168.10.50'>"
"<label class='wl'>Device name in HA</label>"
"<input class='wi' id='stHaName' placeholder='BirdBox'>"
"<label class='wl'>Port</label>"
"<input class='wi' type='number' min='1' max='65535' id='stHaPort'>"
"<label class='wl'>Reporting interval (s)<span class='inf' onclick='sInfo(\"haiv\")'>i</span></label>"
"<input class='wi' type='number' min='30' max='600' id='stHaIv'>"
"<label class='wl'>Username<span class='inf' onclick='sInfo(\"hacred\")'>i</span></label>"
"<input class='wi' id='stHaUser' placeholder='(blank for an anonymous broker)'>"
"<label class='wl'>Password</label>"
"<input class='wi' type='password' id='stHaPass'>"
"<button class='act' style='margin-left:0' onclick='haStat()'>&#128225; Check connection</button>"
"<span class='sts' id='stHaSts'></span>"
/* ── Night Sleep (FSD §14) ──────────────────────────────────────────────────
 * Own section under System. The trigger is the box's own ambient-light
 * reading, so there is nothing here to configure about location or times. */
"<h3 class='sh'>Night Sleep</h3>"
"<p class='sts'>There are no birds at night. When the camera&rsquo;s own view goes dark "
"the box can stop detecting and power the sensor down, then check every few minutes "
"and come back by itself at dawn. Uses what the camera sees &mdash; no location, no "
"clock and no sunrise table, so a shaded spot works correctly.</p>"
"<label class='wl'>After dark<span class='inf' onclick='sInfo(\"night\")'>i</span></label>"
"<select class='wi' id='stNight'>"
"<option value='0'>Stay online (default)</option>"
"<option value='1'>Pause detection, camera off</option>"
"<option value='2'>Deep sleep (battery/solar)</option>"
"</select>"
"<label class='wl'>Check for daylight every<span class='inf' onclick='sInfo(\"nprobe\")'>i</span></label>"
"<select class='wi' id='stNightProbe'>"
"<option value='5'>5 minutes</option><option value='10'>10 minutes (default)</option>"
"<option value='15'>15 minutes</option><option value='30'>30 minutes</option>"
"</select>"
"<button class='act' style='margin-left:0' onclick='nightStat()'>&#127769; Night status</button>"
"<button class='act' onclick='nightWake()'>&#9728;&#65039; Wake now</button>"
"<span class='sts' id='stNightSts'></span>"
"<p class='sts'>Settings apply immediately &mdash; no reboot needed (resolution excepted).</p>"
"<button class='act' style='margin-left:0' onclick='stSave()'>&#128190; Save Settings</button>"
"<span class='sts' id='stSts'></span>"
"<h3 class='sh'>Backup &amp; Restore</h3>"
"<p class='sts'>Download all settings to a file, or restore them from one after a "
"reset or NVS wipe &mdash; so your tuning (zone, sensitivity, confidence&hellip;) "
"survives a re-provision without re-entering it by hand.</p>"
"<button class='act' style='margin-left:0' onclick='cfgExport()'>&#11015;&#65039; Download settings</button>"
"<button class='act' onclick='cfgPick()'>&#11014;&#65039; Restore from file</button>"
"<input type='file' id='cfgFile' accept='.cfg,.txt' style='display:none' onchange='cfgImport(this)'>"
"<span class='sts' id='cfgSts'></span>"
"</div>"
"<div id='maintp' class='pane'>"
"<h3 class='sh' style='margin-top:0'>Statistics window</h3>"
"<p class='sts'>Starts a new statistics window from now: the Statistics charts count only visits from this point on. Nothing is deleted, but the older totals are no longer shown.</p>"
"<button class='act' style='margin-left:0;background:#8a3f3f' onclick='statsReset()'>&#128465; Reset Statistics</button>"
"<span class='sts' id='sResetSts'></span>"
"<h3 class='sh' style='margin-top:0'>Day maintenance</h3>"
"<p class='sts'>Destructive, whole-day operations moved out of the Gallery so they "
"can't be hit by accident while labelling. Pick a day, then delete its photos or "
"wipe it entirely. Cannot be undone.</p>"
"<div class='gbar'><span class='sts' style='margin:0'>Day</span>"
"<select id='mday'></select>"
"<button class='act' style='margin:0' onclick='mtLoad()'>&#8635; Refresh</button>"
"<button class='act' style='margin:0;background:#8a3f3f' onclick='mtDelAll()'>&#128465; Delete all photos</button>"
"<button class='act' style='margin:0;background:#9e3030' onclick='mtWipeDay()'>&#9888; Wipe day (photos+stats)</button>"
"<span class='sts' id='mtSts' style='margin:0'></span></div>"
"<p class='sts'><b>Delete all photos</b> removes every image for the day but leaves "
"the statistics/visit log intact. <b>Wipe day</b> also removes that day&#8217;s rows "
"from the statistics/visit log. To clear all statistics, use the Stats tab.</p>"
"<h3 class='sh'>Erase the card</h3>"
"<p class='sts'><b>Erase all photos and statistics</b> deletes every photo on the card and every "
"statistics log: the visit logs and the per-frame ROI logs. The SD self-test history and your "
"settings are kept. It cannot be undone, so you will be asked to type ERASE.</p>"
"<div class='gbar'>"
"<button class='act' style='margin:0;background:#9e3030' onclick='eraseCard()'>&#9888; Erase all photos and statistics</button>"
"<span class='sts' id='eraseSts' style='margin:0'></span></div>"
"<h3 class='sh'>SD card test</h3>"
"<p class='sts'>Writes 1 MB to the card, reads it back and checks every byte, then "
"deletes it. Reports speed in each direction &mdash; a figure that does <b>not</b> "
"depend on how many photos the day&#8217;s folder holds, unlike the Debug tab&#8217;s "
"&#8220;Frame read from card&#8221;, which times the folder lookup too.</p>"
"<p class='sts'>Run it when you suspect the card, and again now and then so you have "
"something to compare against &mdash; one reading on its own cannot tell you whether "
"this card is slow or just slower than it was. Every run appends a row to "
"<code>/log/sdhealth.csv</code>. It is refused while an event is being saved or "
"identified, and takes a second or two.</p>"
"<div class='gbar'>"
"<button class='act' style='margin:0' onclick='sdTest()'>&#128190; Run SD card test</button>"
"<a class='act' style='margin:0' href='/api/sdhealth' download='sdhealth.csv'>&#128229; Download SD health log</a>"
"<span class='sts' id='sdtSts' style='margin:0'></span></div>"
"<div class='gbar'>"
"<a class='act' style='margin:0' href='/api/backup/logs' download='birdbox-logs.tar'>&#128230; Back up logs</a>"
"<input type='date' id='bkDayIn' style='margin:0'>"
"<button class='act' style='margin:0' onclick='bkDayGo()'>&#128230; Back up captures for one day</button></div>"
"<div class='sts' id='sdtRes'></div>"
"<h3 class='sh'>Factory reset</h3>"
/* Deliberately three plain paragraphs rather than one with inline <b>: the i18n
 * walker matches whole text nodes, and bold tags would split this into nine
 * fragments keyed on strings with significant leading/trailing spaces. */
"<p class='sts'>Erases every stored setting, the saved WiFi network, and the stored "
"iNaturalist login and cloud API keys, then reboots.</p>"
"<p class='sts'>The box comes back up as a fresh unit broadcasting its BirdBox-Config "
"setup network, so you will need a phone or laptop at the box to put it back on WiFi. "
"It will not be reachable at this address until you do.</p>"
"<p class='sts'>Photos, the visit log and your labels on the SD card are not touched.</p>"
"<div class='gbar'>"
"<button class='act' style='margin:0;background:#9e3030' onclick='factoryReset()'>"
"&#9888; Restore factory settings</button>"
"<span class='sts' id='frSts' style='margin:0'></span></div>"
"</div>"
"<div id='dbgp' class='pane'>"
"<h3 class='sh' style='margin-top:0'>System</h3><div id='dSys'></div>"
"<h3 class='sh'>Hardware</h3><div id='dHw'></div>"
"<p class='sts'>Board identity, for comparing a new or suspect module against a "
"known-good one. <b>PSRAM</b> shows the mode and clock this firmware asks for and "
"how much the driver actually found &mdash; a configured mode with <b>0 MB</b> "
"detected means the module enumerated but its memory failed, which is fatal to "
"BirdBox (frame buffers live there). For telling two boards apart, the reliable "
"fields are <b>Flash</b> (id) and the sensor PID on the Camera card; compare "
"like with like, since the chip&#8217;s embedded-PSRAM feature bit does "
"<i>not</i> agree with what esptool prints over serial.</p>"
"<h3 class='sh'>WiFi Link</h3><div id='dWifi'></div>"
"<h3 class='sh'>SD Card</h3><div id='dSd'></div>"
"<h3 class='sh'>Camera</h3><div id='dCam'></div>"
"<h3 class='sh'>Species ID</h3><div id='dCls'></div>"
"<button class='act' style='margin-left:0' onclick='loadDebug()'>&#8635; Refresh</button>"
"<h3 class='sh'>GPIO Test</h3>"
"<p class='sts'>Drives a raw GPIO pin high/low &mdash; use it to find which pin an "
"unlabeled onboard LED is wired to by trying numbers and watching the board. Camera, "
"SD and flash/PSRAM pins are refused; the pin reverts to input on reboot.</p>"
"<label class='wl'>GPIO number</label>"
"<input class='wi' id='dbgGpioNum' type='number' min='0' max='48' value='2' style='max-width:120px'>"
"<button class='act' onclick='dbgGpio(1)'>&#128161; On</button>"
"<button class='act' onclick='dbgGpio(0)'>Off</button>"
"<span class='sts' id='dbgGpioSts'></span>"
"</div>"
"<div id='wifip' class='pane'>"
"<h3 class='sh' style='margin-top:0'>WiFi Network</h3>"
"<div class='sts' id='wfConn'>&hellip;</div>"
"<button class='act' style='margin:6px 0 6px' onclick=\"wfScan('wfSid','wfNets','wfSts')\">&#128246; Scan Networks</button>"
"<div class='sts' id='wfSts'></div><div id='wfNets'></div>"
"<form action='/wifi-save' method='POST'>"
"<input type='hidden' name='slot' value='0'>"
"<label class='wl'>Primary SSID</label>"
"<input class='wi' id='wfSid' name='ssid' placeholder='tap network or type' required>"
"<label class='wl'>Password</label>"
"<input class='wi' name='pass' type='password' placeholder='leave blank if open'>"
"<br><button class='act' type='submit'>Connect &amp; Save</button></form>"
"<h3 class='sh'>Alternative Network (alt1)</h3>"
"<p class='sts'>A fallback AP, tried when the primary is unreachable and used for "
"failover in service. Shares the IP setting below &mdash; a single static address "
"only works if both APs are on the same subnet, otherwise use DHCP. Save with a "
"blank SSID to remove it.</p>"
"<button class='act' style='margin:0 0 6px' onclick=\"wfScan('wfSid2','wfNets2','wfSts2')\">&#128246; Scan Networks</button>"
"<div class='sts' id='wfSts2'></div><div id='wfNets2'></div>"
"<form action='/wifi-save' method='POST'>"
"<input type='hidden' name='slot' value='1'>"
"<label class='wl'>Alternative SSID</label>"
"<input class='wi' id='wfSid2' name='ssid' placeholder='tap network or type'>"
"<label class='wl'>Password</label>"
"<input class='wi' name='pass' type='password' placeholder='leave blank if open'>"
"<br><button class='act' type='submit'>Save Alternative</button></form>"
"<h3 class='sh'>IP Configuration</h3>"
"<form action='/api/ipconfig/save' method='POST'>"
"<label class='wr'><input type='radio' name='mode' value='dhcp' id='ipDhcp' checked "
"onchange='ipModeChange()'> Automatic (DHCP)</label>"
"<label class='wr'><input type='radio' name='mode' value='static' id='ipStatic' "
"onchange='ipModeChange()'> Static IP</label>"
"<div id='ipFields' style='display:none'>"
"<label class='wl'>IP Address</label><input class='wi' name='ip' id='ipAddr'>"
"<label class='wl'>Subnet Mask</label><input class='wi' name='mask' id='ipMask'>"
"<label class='wl'>Gateway</label><input class='wi' name='gw' id='ipGw'>"
"<label class='wl'>DNS Server</label><input class='wi' name='dns' id='ipDns' placeholder='optional'>"
"</div>"
"<p class='sts'>Saving reboots the device to apply. If a static IP is unreachable afterward, "
"plug the unit in, wait about 1 s, then hold the BOOT button about 8 s to reset WiFi + IP settings.</p>"
"<button class='act' type='submit'>Save &amp; Apply</button></form>"
"<h3 class='sh'>Radio Power</h3>"
"<p class='sts'>Lower transmit power cuts the current spike each transmit draws. Try a lower step on a box whose link stalls while its supply sags; full power gives the most range. Applies at once, no reboot.</p>"
"<select class='wi' id='txPow'>"
"<option value='84'>Full (21 dBm, default)</option>"
"<option value='68'>17 dBm</option>"
"<option value='52'>13 dBm</option>"
"<option value='40'>10 dBm</option>"
"<option value='28'>7 dBm</option></select>"
"<button class='act' onclick='txPowSave()'>Apply</button>"
"<div class='sts' id='txPowSts'></div>"
"<h3 class='sh'>Device</h3>"
"<button class='act' onclick='rebootDev()'>&#128260; Reboot Now</button>"
"</div>"
"<div id='otap' class='pane'>"
"<h3 class='sh' style='margin-top:0'>Firmware Update</h3>"
"<p class='sts'>Running version: v" FIRMWARE_VERSION "</p>"
"<p class='sts' id='updSts'></p>"
"<p class='sts'>Upload a birdbox-vX.Y.Z.bin release. The device flashes it to the "
"inactive slot and reboots into it immediately; if that image never boots cleanly, "
"the previous version resumes automatically on the next boot (dual OTA partitions, "
"FSD &sect;8) &mdash; a bad upload can't brick the device. Don't power-cycle mid-upload.</p>"
"<input type='file' id='otaFile' accept='.bin'>"
"<button class='act' onclick='otaUpload()'>&#11014; Upload &amp; Flash</button>"
"<div class='sts' id='otaProg'></div>"
"<h3 class='sh'>Flash from GitHub release</h3>"
"<p class='sts'>Pull a published release straight from GitHub &mdash; the device "
"downloads and flashes it itself over HTTPS (no PC needed). Repo-locked to this "
"project's releases; same dual-partition rollback as a manual upload.</p>"
"<div class='gbar'><select id='ghRel'><option>Load releases&hellip;</option></select>"
"<button class='act' style='margin:0' onclick='ghLoad()'>&#8635; Reload</button>"
"<button class='act' style='margin:0;background:#3f8a4f' onclick='ghFlash()'>&#11015;&#65039; Download &amp; flash</button></div>"
"<div class='gprog' id='ghProg' style='display:none'>"
"<div class='gprogbar'><div class='gprogfill' id='ghFill'></div></div>"
"<span class='gprogtxt' id='ghTxt'></span></div>"
"<div class='sts' id='ghSts'></div>"
"</div>"
/* Shared settings-info modal: one instance, filled by sInfo() from the SINFO
 * table; click the backdrop or the X to dismiss. */
"<div class='ipop' id='ipop' onclick='if(event.target===this)ipClose()'>"
"<div class='ipbox'><span class='ipx' onclick='ipClose()'>&#10005;</span>"
"<h4 id='ipT'></h4><div id='ipD'></div>"
"<div class='iprow'><b id='ipDefL'>Default:</b> <span id='ipDef'></span></div>"
"<div class='iprow'><b id='ipAltL'>Alternatives:</b> <span id='ipAlt'></span></div>"
"</div></div>"
/* Species-info panel (v2.94), opened from the live reference card's name block.
 * Every LABEL here is static markup so applyLang can translate it - applyLang
 * walks the body's text nodes once and does not re-walk anything JS inserts
 * later (the standing Phase 3 limitation), so a label built in JS would stay
 * English forever. Only the VALUES are filled in by spiRender. */
"<div class='evov' id='evov' onclick='if(event.target===this)evClose()'>"
"<div class='evtop'><span class='evsp' id='evsp'></span>"
"<span class='evcap' id='evcap'></span>"
"<button class='evx' onclick='evClose()' title='close'>&#10005;</button></div>"
"<div class='evbigw'><img class='evbig' id='evbig' alt=''></div>"
"<div class='evstrip' id='evstrip'></div>"
"</div>"
"<div class='spop' id='spop' onclick='if(event.target===this)spiClose()'>"
"<div class='spbox'><span class='spx' onclick='spiClose()'>&#10005;</span>"
"<h4 id='spiT'></h4>"
"<div class='spsub'><i id='spiL'></i><span class='spcf' id='spiC'></span></div>"
"<div class='spph' id='spiPh' ontouchstart='spiTS(event)' ontouchend='spiTE(event)'>"
"<button class='spnav spprev' id='spiPrev' onclick='spiNav(-1)'>&#8249;</button>"
"<a id='spiLink' target=_blank rel=noopener><img id='spiImg' alt=''></a>"
"<button class='spnav spnext' id='spiNext' onclick='spiNav(1)'>&#8250;</button>"
"</div>"
"<div class='spdots' id='spiDots'></div>"
"<div class='spcred' id='spiCred'></div>"
"<div class='sprow'><b>Class</b> <span id='spiCls'></span></div>"
"<div class='sprow'><b>Order</b> <span id='spiOrd'></span></div>"
"<div class='sprow'><b>Family</b> <span id='spiFam'></span></div>"
"<div class='sprow' id='spiStRow'><b>Status</b> <span id='spiSt'></span></div>"
"<div class='sprow' id='spiObsRow'><b>On iNaturalist</b> <span id='spiObs'></span></div>"
"<div class='spsumh' id='spiSumH'>Summary from Wikipedia</div>"
"<div class='spsum' id='spiSum'></div>"
"<div class='spsum' id='spiErr' style='opacity:.6'>Details unavailable</div>"
"<div class='spbtns'>"
"<a class='spbtn' id='spiWiki' target=_blank rel=noopener>Read on Wikipedia</a>"
"<a class='spbtn' id='spiInat' target=_blank rel=noopener>iNaturalist page</a>"
"</div>"
"</div></div>"
"<script>"
"var g_stV='a',g_bv=[],g_bvSel=-1,g_yrCur='';"
"function stView(v){g_stV=v;$g('stA').style.display=v==='a'?'':'none';$g('stB').style.display=v==='b'?'':'none';"
"if(v==='b')bvLoad();}"
"function tabMenu(ev){ev.stopPropagation();$g('tabSet').classList.remove('open');$g('tabStats').classList.toggle('open');}"
"function statsPick(v,ev){ev.stopPropagation();$g('tabStats').classList.remove('open');"
"show('statsp',$g('tabStatsBtn'));stView(v);}"
"document.addEventListener('click',function(){$g('tabStats').classList.remove('open');$g('tabSet').classList.remove('open');});"
"function bvLoad(y){"
"var sel=$g('bvYear'),tb=$g('bvTable');"
"if(y===undefined)y=sel.value!==''?sel.value:String(new Date().getFullYear());"
"fetch('/api/stats/best?year='+encodeURIComponent(y)).then(r=>r.json()).then(function(d){"
"var cy=new Date().getFullYear(),ys=d.years.slice().sort((a,b)=>b-a);"
"if(ys.indexOf(cy)<0)ys.unshift(cy);"
"sel.innerHTML='';"
"ys.forEach(function(v){var o=document.createElement('option');o.value=String(v);o.textContent=String(v);sel.appendChild(o);});"
"var all=document.createElement('option');all.value='0';all.textContent='All time';sel.appendChild(all);"
"sel.value=String(d.year);"
"g_bv=d.species;g_bvSel=-1;"
"tb.innerHTML='';"
"var hr=document.createElement('tr');"
"['Species','Visits','First seen','Last seen','iNaturalist'].forEach(function(t){var th=document.createElement('th');th.className='sth';th.textContent=t;hr.appendChild(th);});"
"tb.appendChild(hr);"
"g_bv.forEach(function(s,i){"
"var tr=document.createElement('tr');tr.style.cursor='pointer';tr.onclick=function(){bvDetail(i);bvPopup(s);};"
"var c1=document.createElement('td');c1.textContent=s.sp;tr.appendChild(c1);"
"var c2=document.createElement('td');c2.textContent=String(s.n);tr.appendChild(c2);"
"var c3=document.createElement('td');c3.textContent=s.first.replace('T',' ');tr.appendChild(c3);"
"var c4=document.createElement('td');c4.textContent=s.last.replace('T',' ');tr.appendChild(c4);"
"var c5=document.createElement('td');var ln=document.createElement('a');"
"ln.target='_blank';ln.rel='noopener';ln.textContent='iNat';ln.style.display='none';"
"ln.onclick=function(ev){ev.stopPropagation();};c5.appendChild(ln);tr.appendChild(c5);"
"bvTaxon(s.latin,ln);"
"tb.appendChild(tr);});"
"$g('bvTotal').textContent=g_bv.length+' species \\u00b7 '+d.years.length+' year(s) on the card \\u2014 click a species for its two best visits'+(d.overflow?' \\u00b7 '+d.overflow+' more not shown':'');"
"$g('bvList').innerHTML='';$g('yrref').classList.remove('on');"
"}).catch(function(){$g('bvTotal').textContent='could not load best visits';});}"
/* Same link as the Live view's species card: the taxon page, found the way
 * refShow finds it (a species search, then the hit whose name IS the binomial).
 * No match, no link. Cached per binomial for the life of the page. */
"var g_taxId={};"
"function bvTaxon(la,ln){if(!la)return;"
"if(g_taxId[la]!==undefined){if(g_taxId[la]){ln.href='https://www.inaturalist.org/taxa/'+g_taxId[la];ln.style.display='';}return;}"
"fetch('https://api.inaturalist.org/v1/taxa?rank=species&per_page=8&locale='+spiLoc()+'&q='+encodeURIComponent(la))"
".then(function(r){return r.json();}).then(function(j){"
"var rs=(j&&j.results)||[],lc=la.toLowerCase(),id=0;"
"for(var i=0;i<rs.length;i++){if(rs[i]&&String(rs[i].name).toLowerCase()===lc){id=rs[i].id;break;}}"
"g_taxId[la]=id;"
"if(id){ln.href='https://www.inaturalist.org/taxa/'+id;ln.style.display='';}"
"}).catch(function(){});}"
/* Shows the Year card for a row: the Live reference card, drawn at the top of
 * this view. The lookup is shared but draws nothing, so the Live card keeps
 * what it showed. */
"function bvPopup(s){var la=spLatin(s.sp+' ('+s.latin+')');if(!la)return;"
"g_yrCur=la;"
"spLookup(la,function(){if(g_yrCur!==la)return;refRender(la,s.sp,g_ref[la],0,1);refInit(1);});}"
"function bvDetail(i){g_bvSel=i;var s=g_bv[i],el=$g('bvList');"
"var h=document.createElement('h3');h.className='sh';h.textContent='Best visits: '+s.sp;"
"var grid=document.createElement('div');grid.className='grid';"
"s.v.forEach(function(v){"
"var it=document.createElement('div');it.className='gitem';"
"var a=document.createElement('a');a.href=v.f;a.target='_blank';a.onclick=function(ev){return evA(this,ev);};"
"var im=document.createElement('img');im.loading='lazy';im.src=v.f;a.appendChild(im);it.appendChild(a);"
"var m=document.createElement('div');m.className='gmeta';"
"var sp1=document.createElement('span');sp1.textContent=v.ts.replace('T',' ')+' \\u00b7 '+v.pct+'%'+(v.c?' \\u00b7 \\u2713 confirmed':'');m.appendChild(sp1);it.appendChild(m);"
"grid.appendChild(it);});"
"el.innerHTML='';el.appendChild(h);el.appendChild(grid);"
"var note=document.createElement('p');note.className='sts';note.textContent='Click a photo to see every frame of that visit.';el.appendChild(note);}"
"function show(id,btn){"
"document.querySelectorAll('.pane').forEach(e=>e.classList.remove('on'));"
"document.querySelectorAll('.tab').forEach(e=>e.classList.remove('on'));"
"document.getElementById(id).classList.add('on');btn.classList.add('on');"
"var lv=document.getElementById('live');"
"if(id==='livep'){if(lv.src.indexOf('/stream')<0){liveArm();lv.src=streamUrl();}}"
"else{lv.src='';}"   /* stop streaming while hidden — frees a stream slot */
"if(id==='galleryp'){loadDays();gRcPoll();"
"if(!g_nbBound){var gg=$g('grid');if(gg){gg.addEventListener('dblclick',nbDbl);g_nbBound=true;}}}"
"if(id==='statsp')loadStats();"
"if(id==='setp')stLoad();"
"function eraseCard(){var t=prompt('This deletes EVERY photo and ALL statistics on this SD card, and cannot be undone.\\n\\nType ERASE to continue.');"
"if(t!=='ERASE'){if(t!==null)alert('Not erased: you must type ERASE exactly.');return;}"
"if(!confirm('Last check: erase all photos and statistics now?'))return;"
"var b=$g('eraseSts');b.textContent='erasing...';"
"fetch('/api/erase',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'confirm=ERASE'}).then(x=>x.json()).then(j=>{"
"b.textContent=j.ok?'erased '+j.photos+' photos; statistics cleared':'not erased: '+j.err;"
"if(j.ok&&typeof loadDays==='function')loadDays();}).catch(e=>{b.textContent='request failed: '+e;});}"
"function bkDayGo(){var v=$g('bkDayIn').value;if(v)location.href='/api/backup/captures?day='+encodeURIComponent(v);}"
"function sdTest(){var b=$g('sdtSts'),r=$g('sdtRes');"
"b.textContent='running…';r.textContent='';"
"fetch('/api/sdtest',{method:'POST'}).then(x=>x.json()).then(j=>{"
"b.textContent='';"
"if(!j.ok&&j.err){r.innerHTML='<b style=\"color:#e88\">'+j.err+'</b>';return;}"
"var w=(j.writeKbs/1024).toFixed(2),rd=(j.readKbs/1024).toFixed(2);"
"var ok=j.verify?'<b style=\"color:#8e8\">verified byte for byte</b>'"
":'<b style=\"color:#e88\">VERIFY FAILED at byte '+j.badAt+' — replace this card</b>';"
"r.innerHTML='write <b>'+w+' MB/s</b> ('+j.writeMs+' ms) &middot; read <b>'+rd"
"+' MB/s</b> ('+j.readMs+' ms) &middot; '+ok;"
"}).catch(e=>{b.textContent='';r.textContent='request failed: '+e;});}"
"if(id==='maintp')mtLoad();"
"if(id==='dbgp')loadDebug();"
"if(id==='wifip'){ipLoad();wfCfg();}"
"if(id==='otap')ghLoad();}"
/* ── iNaturalist reference photo for the identified species (v2.92) ────────
 * The BROWSER asks iNaturalist directly and the img loads from iNat's own CDN.
 * api.inaturalist.org answers with Access-Control-Allow-Origin colon star, so
 * no device-side proxy is needed - and nothing is fetched, decoded or stored on
 * the ESP32. That is the point: internal DRAM is what mbedTLS competes for
 * (section 7, the cert-bundle history), and a decorative photo must never
 * contend with the classification path for it. If the viewing phone has no
 * internet the panel simply stays hidden; the name badges are unaffected.
 *
 * g_ref caches per page load, keyed on the binomial. A miss is stored as {} so
 * a species with no usable photo is not re-queried on every 2 s poll; null
 * means "request in flight". Declared HERE, above tick(), because tick() runs
 * once immediately - var hoisting would otherwise leave the cache undefined on
 * that first call. */
"var g_ref={},g_refCur='',g_refCo='',g_refCf=0,g_refQ={};"
/* The binomial is the parenthesised half of the localized display name, e.g.
 * "Kjottmeis (Parus major)". Non-species outcomes - unclassified, no bird,
 * Uidentifisert fugl - carry no parentheses and correctly yield "", which is
 * what keeps the panel hidden unless a real species was identified. Require
 * two words with the genus capitalised before spending a request on it. */
"function spLatin(n){if(!n)return '';"
"var a=n.lastIndexOf('('),b=n.lastIndexOf(')');if(a<0||b<a+4)return '';"
"var s=n.slice(a+1,b).trim(),p=s.split(' ');"
"if(p.length!==2||!p[0]||!p[1])return '';"
"if(p[0].charAt(0)!==p[0].charAt(0).toUpperCase())return '';return s;}"
"var UIVER='" FIRMWARE_VERSION "';"
"function refHide(){var e=$g('livref');if(e)e.classList.remove('on');g_refCur='';}"
/* The common name comes from the DEVICE, not from iNat: s.species is already
 * run through species_i18n and therefore follows the Language setting, whereas
 * iNat's preferred_common_name is English ("Great Tit"). Everything left of the
 * parenthesis is that localized name. iNat's own name is kept only as a
 * fallback for the case where the device somehow sent a bare binomial. */
"function spCommon(n){if(!n)return '';var a=n.lastIndexOf('(');"
"return (a>0?n.slice(0,a):n).trim();}"
/* Minimize is a per-browser view preference, so it lives in localStorage, not
 * in device settings - two people watching the same box can disagree. Wrapped
 * because a browser with storage disabled must still toggle, just not remember. */
/* The Live card and the Year statistics card are the same card in two places.
 * k selects the Year one; its minimized state has its own key. */
"function refEls(k){return k?{e:$g('yrref'),b:$g('yrrefb'),x:$g('yrfx'),key:'bbYearMin'}"
":{e:$g('livref'),b:$g('livrefb'),x:$g('rfx'),key:'bbRefMin'};}"
"function refBtn(m,k){var b=refEls(k).x;if(b){b.innerHTML=m?'\\uD83D\\uDDBC':'\\u00D7';"
"b.title=m?'show reference photo':'minimize';}}"
"function refToggle(k){var R=refEls(k);if(!R.e)return;"
"var m=!R.e.classList.contains('min');R.e.classList.toggle('min',m);"
"try{localStorage.setItem(R.key,m?'1':'0');}catch(x){}refBtn(m,k);}"
"function refInit(k){var R=refEls(k),m=false;try{m=localStorage.getItem(R.key)==='1';}catch(x){}"
"if(R.e)R.e.classList.toggle('min',m);refBtn(m,k);}"
/* The thumbnail is iNat's 75px square; the link opens the medium (~500px) copy
 * in a new tab. The attribution line is NOT optional - these photos are CC
 * licensed (BY-NC and similar), so the credit renders with every image. */
"function refRender(la,co,d,cf,k){var R=refEls(k),e=R.e,b=R.b;if(!e||!b)return;"
"if(!d||!d.t){e.classList.remove('on');return;}"
/* Two affordances, deliberately split (v2.94): the THUMBNAIL keeps its original
 * link to iNat's medium copy, and the NAME BLOCK is a button that opens the
 * species panel. Folding both into the old single <a> would have stolen the
 * gesture that already shipped in v2.92. */
"var h='<a href=\"'+esc(d.b)+'\" target=_blank rel=noopener>'"
"+'<img src=\"'+esc(d.t)+'\" alt=\"'+esc(la)+'\">'"
"+'<\\/a>'"
"+'<button type=button class=rfi onclick=\"spiOpen('+(k?'g_yrCur':'')+')\">'"
"+'<div class=rfn>'+esc(co||d.c||la)+'<\\/div>'"
"+'<div class=rfl>'+esc(la)+'<\\/div>'"
"+(cf?'<div class=rfc>'+cf+'%<\\/div>':'')"
"+'<\\/button>'"
"+'<div class=rfa>'+esc(d.a||'iNaturalist')+'<\\/div>';"
"if(b.dataset.v!==h){b.dataset.v=h;b.innerHTML=h;}e.classList.add('on');}"
/* SCAN the results for an exact binomial match - never trust the first hit.
 * q= is fuzzy and ranks by its own relevance: "Pica pica" returns *Dryobates
 * pubescens* first (a woodpecker - "Pica" matches Picidae/Piciformes) with the
 * real magpie only second, so a per_page=1 lookup would either caption Skjaere
 * with a woodpecker or, with the name check, silently show nothing at all for
 * one of this feeder's commonest birds. Ask for several and pick the one whose
 * name IS the binomial. Captioning a bird with the wrong species is worse than
 * showing no photo, so an unmatched reply still stores {} and shows nothing. */
"function refShow(name,cf){var la=spLatin(name),co=spCommon(name);"
"if(!la){refHide();return;}"
/* The localized name and confidence are kept alongside the current binomial so
 * the species panel can head itself with the DEVICE's name (species_i18n, which
 * follows the Language setting) instead of iNat's English one (v2.94). */
"g_refCur=la;g_refCo=co;g_refCf=cf||0;"
"if(g_ref[la]!==undefined){refRender(la,co,g_ref[la],cf);return;}"
"spLookup(la,function(){if(g_refCur===la)refRender(la,co,g_ref[la],cf);});}"
/* spLookup fills g_ref[la] once and then calls every caller waiting on it. It
 * draws nothing. A second caller while the first request is in flight joins the
 * queue instead of starting another request. */
"function spLookup(la,done){"
"if(g_ref[la]===null){(g_refQ[la]=g_refQ[la]||[]).push(done);return;}"
"if(g_ref[la]!==undefined){done();return;}"
"g_ref[la]=null;g_refQ[la]=[done];"
"fetch('https://api.inaturalist.org/v1/taxa?rank=species&per_page=8&locale='+spiLoc()+'&q='+encodeURIComponent(la))"
".then(function(r){return r.json();}).then(function(j){"
"var rs=(j&&j.results)||[],lc=la.toLowerCase(),hit=null;"
"for(var i=0;i<rs.length;i++){"
"if(rs[i]&&rs[i].default_photo&&String(rs[i].name).toLowerCase()===lc){hit=rs[i];break;}}"
"if(!hit)g_ref[la]={};"
/* `id` is kept (v2.94): the species panel needs the taxon id for its detail
 * call, and without it that lookup would have to re-run this fuzzy q= search
 * and re-solve the Pica-pica problem from scratch. */
"else{var p=hit.default_photo;"
"g_ref[la]={id:hit.id,t:p.square_url||p.url,b:p.medium_url||p.url,"
"a:p.attribution||'',c:hit.preferred_common_name||''};}"
"spLookupDone(la);})"
".catch(function(){g_ref[la]={};spLookupDone(la);});}"
"function spLookupDone(la){var q=g_refQ[la]||[];delete g_refQ[la];q.forEach(function(f){f();});}"
/* ── Species info panel (v2.94) ────────────────────────────────────────────
 * Opened from the reference card's name block. Same rule as the card: the
 * BROWSER fetches this and nothing touches the ESP32 - no firmware fetch, no
 * decode, no SD cache, no extra TLS. Internal DRAM is the pool mbedTLS competes
 * for, and reference material must never contend with the classification path.
 *
 * The detail record is a fixed ~75 KB and CANNOT be trimmed - the v1 API ignores
 * a fields= parameter (measured: byte-identical response). So it is fetched
 * LAZILY, on first open of a species, and never from the 2 s status poll: a bird
 * identified and never clicked costs nothing at all. taxon_photos rides along in
 * that same payload, so the photo scroller adds no JSON, only the images the
 * viewer actually steps to. */
"var g_spi={la:'',i:0};"
/* iNat locale for the reference lookups (v2.95). This is NOT the same code as
 * LANGC, the i18n.txt column: the UI's Norwegian column is "no", and iNat
 * answers `locale=no` with a record whose preferred_common_name, wikipedia_url
 * AND wikipedia_summary are all null - as does `locale=nn`. The working code is
 * `nb`, which returns "Kjottmeis", an nb.wikipedia.org URL and a Norwegian
 * summary. Guessing "no" here would silently blank the whole panel body, so the
 * two maps are deliberately separate. g_lang is read defensively because it is
 * assigned further down the script than the first tick() that can reach here. */
"var INATLOC=['en','nb'];"
"function spiLoc(){var L=(typeof g_lang==='number')?g_lang:0;return INATLOC[L]||'en';}"
"function spiClose(){var e=$g('spop');if(e)e.style.display='none';}"
/* wikipedia_summary contains real markup - "The <b>great tit</b> (<i>Parus
 * major</i>) is..." - which esc() would render as literal angle-bracket text.
 * Escape first, THEN re-enable only the two inline tags Wikipedia uses: links,
 * scripts and attributes stay inert because esc() already neutralised the
 * opening bracket. Assigning the raw string to innerHTML would not.
 *
 * The closing bracket is matched BARE, not as &gt; (v2.96). esc() escapes only
 * & < and " - it does NOT touch > - so after escaping, "<b>" is "&lt;b>" and a
 * regex looking for "&lt;b&gt;" never matches. That shipped in v2.94 and put
 * literal <b>/<i> on screen in the summary, which is exactly what the sanitiser
 * existed to prevent. Operator caught it.
 *
 * The second pass strips ANY other tag that survived, so no markup can ever
 * reach the reader as visible codes even if Wikipedia introduces one we have
 * not seen. A survey of 14 summaries (7 species x nb/en) found only <b> and
 * <i>, but that is a sample, not a guarantee. It runs after the first pass and
 * cannot eat the real tags, which by then start with a bare bracket rather than
 * &lt;. A stray comparison ("x < y") is untouched: the pattern needs a letter
 * immediately after the escaped bracket. */
"function wsum(s){return esc(String(s||''))"
".replace(/&lt;(\\/?)(b|i)>/g,'<$1$2>')"
".replace(/&lt;\\/?[a-zA-Z][^>]*>/g,'');}"
/* Photo counts VARY per taxon (measured: 10 for Parus major, 12 for Pica pica,
 * Pyrrhula pyrrhula and Perisoreus infaustus), so everything reads .length and
 * a 1-photo taxon renders with no arrows and no dots. With no detail record yet
 * this falls back to the card's single default photo so the panel is never
 * empty while the fetch is in flight. */
"function spiPhotos(){var d=g_ref[g_spi.la];if(!d)return [];"
"var t=d.det;if(t&&t.ph&&t.ph.length)return t.ph;"
"return d.t?[{s:d.t,m:d.b,a:d.a||'',n:''}]:[];}"
"function spiNav(dl){var n=spiPhotos().length;if(n<2)return;"
"g_spi.i=(g_spi.i+dl+n)%n;spiRender();}"
"function spiGo(k){g_spi.i=k;spiRender();}"
"var g_spiX=0;"
"function spiTS(ev){g_spiX=ev.changedTouches[0].clientX;}"
"function spiTE(ev){var dx=ev.changedTouches[0].clientX-g_spiX;"
"if(Math.abs(dx)>40)spiNav(dx<0?1:-1);}"
"function spiRender(){var la=g_spi.la,d=g_ref[la];if(!d)return;"
"var t=d.det,loading=(t===null);"
/* Header name is the DEVICE's localized one, not iNat's English one. */
"$g('spiT').textContent=g_refCo||d.c||la;"
"$g('spiL').textContent=la;"
"$g('spiC').textContent=g_refCf?(g_refCf+'%'):'';"
"var ph=spiPhotos(),n=ph.length,i;"
"if(g_spi.i>=n)g_spi.i=0;d.pi=g_spi.i;"
"var im=$g('spiImg'),lk=$g('spiLink');"
"if(n){var p=ph[g_spi.i];"
"if(im.getAttribute('src')!==p.s)im.src=p.s;"
"lk.href=p.n||p.m||p.s;"
/* The credit belongs to the photo currently shown and is re-rendered on every
 * step - a stale line would mis-credit a named photographer. Licences differ
 * per photo WITHIN one species (Pica pica: 4 of 12 are all-rights-reserved),
 * so this is never optional and never dropped. */
"$g('spiCred').textContent=p.a||'iNaturalist';"
/* Only the neighbours are preloaded, so a 12-photo species costs one image on
 * open and one per step instead of all twelve up front. */
"if(n>1){var a1=new Image(),a2=new Image();"
"a1.src=ph[(g_spi.i+1)%n].s;a2.src=ph[(g_spi.i+n-1)%n].s;}}"
"else{im.removeAttribute('src');$g('spiCred').textContent='';}"
"var dz='';"
"for(i=0;i<n;i++)dz+='<span class=\"spdot'+(i===g_spi.i?' on':'')+'\" onclick=\"spiGo('+i+')\"><\\/span>';"
"if(n>1)dz+='<span class=spn>'+(g_spi.i+1)+' / '+n+'<\\/span>';"
"$g('spiDots').innerHTML=n>1?dz:'';"
"$g('spiPrev').style.display=n>1?'':'none';"
"$g('spiNext').style.display=n>1?'':'none';"
"var sv=function(id,v){var e=$g(id);if(e)e.textContent=v||'';};"
/* class/order/family are picked BY RANK, never by array position - rank sets
 * are not uniform across taxa (the Parus chain carries a subphylum), so index
 * arithmetic would silently mislabel. */
"sv('spiCls',t&&t.cls);sv('spiOrd',t&&t.ord);sv('spiFam',t&&t.fam);"
/* conservation_statuses is a list of PER-AUTHORITY assessments, not a global
 * IUCN verdict (Parus major comes back as "LC, Finnish Red List 2019" with the
 * flat conservation_status null), so the authority is named in the row. Empty
 * list means the row is hidden, not printed as "unknown". */
"var sr=$g('spiStRow');"
"if(t&&t.st){sv('spiSt',t.st+(t.sta?(' ('+t.sta+')'):''));sr.style.display='';}"
"else sr.style.display='none';"
"var orow=$g('spiObsRow');"
"if(t&&t.obs){sv('spiObs',String(t.obs));orow.style.display='';}"
"else orow.style.display='none';"
"var su=$g('spiSum'),sh=$g('spiSumH'),er=$g('spiErr');"
"su.style.display='none';sh.style.display='none';er.style.display='none';"
"if(loading)su.style.display='';"
"else if(t&&t.sum){su.innerHTML=wsum(t.sum);su.style.display='';sh.style.display='';}"
"else if(t&&(t.cls||t.ph&&t.ph.length))su.style.display='none';"
"else er.style.display='';"
"if(loading)su.textContent='\\u2026';"
"var W=$g('spiWiki');"
/* wikipedia_url arrives with a RAW SPACE ("…/wiki/Parus major"), so encode it. */
"if(t&&t.w){W.href=encodeURI(t.w);W.style.display='';}else W.style.display='none';"
"var I=$g('spiInat');"
"if(d.id){I.href='https://www.inaturalist.org/taxa/'+d.id;I.style.display='';}"
"else I.style.display='none';}"
"function spiFetch(la,id){var d=g_ref[la];if(!d)return;"
"d.det=null;d.detLoc=spiLoc();spiRender();"
"fetch('https://api.inaturalist.org/v1/taxa/'+id+'?locale='+spiLoc())"
".then(function(r){return r.json();}).then(function(j){"
"var x=(j&&j.results&&j.results[0])||null;"
"if(!x){d.det={};spiRender();return;}"
"var an={},A=x.ancestors||[],i;"
"for(i=0;i<A.length;i++)if(A[i]&&A[i].rank)an[A[i].rank]=A[i].name||'';"
/* Trimmed down to the four fields per photo that get rendered - there is no
 * reason to hold ten full photo objects plus ancestors and children in memory
 * once the panel has read what it needs. */
"var ph=[],TP=x.taxon_photos||[];"
"for(i=0;i<TP.length;i++){var p=TP[i]&&TP[i].photo;if(!p)continue;"
"ph.push({s:p.small_url||p.square_url||p.url,m:p.medium_url||p.large_url||p.url,"
"a:p.attribution||'',n:p.native_page_url||''});}"
"var CS=x.conservation_statuses||[],cs=CS[0]||null;"
"for(i=0;i<CS.length;i++){var pn=(CS[i]&&CS[i].place&&CS[i].place.name)||'';"
"if(/norw|norge|nordic/i.test(pn)){cs=CS[i];break;}}"
"d.det={cls:an['class']||'',ord:an['order']||'',fam:an['family']||'',"
"sum:x.wikipedia_summary||'',w:x.wikipedia_url||'',obs:x.observations_count||0,"
"st:(cs&&cs.status)||'',sta:(cs&&cs.authority)||'',ph:ph};"
"spiRender();})"
".catch(function(){d.det={};spiRender();});}"
/* The scroll index is remembered per species for the page load, so reopening
 * the same bird lands where you left it while a different bird starts at 0. It
 * is NOT persisted: an open modal is a transient state, unlike the card's
 * minimize, which is a real per-browser preference and does live in localStorage. */
"function spiOpen(la){la=la||g_refCur;var d=g_ref[la];"
"if(!la||!d||!d.id)return;"
"g_spi.la=la;g_spi.i=d.pi||0;"
"var e=$g('spop');if(!e)return;e.style.display='flex';"
/* Re-fetch when the Language setting changed since this species was cached -
 * the cached record holds a summary and a Wikipedia URL in the OLD language. */
"if(d.det===undefined||d.detLoc!==spiLoc())spiFetch(la,d.id);else spiRender();}"
"document.addEventListener('keydown',function(ev){"
"var e=$g('spop');if(!e||e.style.display!=='flex')return;"
"if(ev.key==='Escape')spiClose();"
"else if(ev.key==='ArrowLeft')spiNav(-1);"
"else if(ev.key==='ArrowRight')spiNav(1);});"
"function tick(){fetch('/api/status').then(r=>r.json()).then(s=>{"
"var t=(s.time?('\\uD83D\\uDD52 '+s.time+' ('+s.clockSrc+')'):'\\uD83D\\uDD52 clock not set')+' | '"
"+s.ip+' | RSSI '+s.rssi+' dBm | heap '+Math.round(s.heap/1024)+' KB | up '+s.uptime+' s'"
"+' | SD '+(s.sdPresent?s.sdFreeMB+' MB free':'none')"
"+' | motion '+(s.motion?'ACTIVE':'idle')+' | events '+s.events"
"+(s.quarantineS>0?(' | \\u23F3 quarantine '+s.quarantineS+'s'):'');"
"if(s.lastEvent)t+=' | last: <a href=\"'+s.lastEvent+'\">'+s.lastEvent.split('/').pop()+'</a>';"
"if(s.species)t+=' ('+s.species+')';"
"document.getElementById('sts').innerHTML=t;"
"window.g_hot=(s.tempLevel===2);window.g_asleep=!!s.camAsleep;"
"var tl=$g('tmpl');if(tl&&s.tempC>-100){var col=s.tempLevel===2?'#ff5050':(s.tempLevel===1?'#e0a030':'#9fb');"
"var cap=s.tempLevel===1&&s.streamUsed>0&&(typeof g_fps==='undefined'||g_fps===0||g_fps>2);"
"tl.style.color=col;tl.textContent='chip '+s.tempC.toFixed(1)+' \\u00b0C'+(s.tempLevel===2?' - HOT: live stream paused':(s.tempLevel===1?' - warm'+(cap?' \\u00b7 stream reduced to 2 fps':''):''));}"
"$g('hip').textContent=s.ip;"
/* Species overlay in the live view: the last event's species + confidence with a
 * Dompap avatar. Shown (and pops) on a NEW event — keyed to the events count, so
 * two events of the same species still re-trigger — then AUTO-HIDES after
 * SP_TTL_MS (3 min) so it doesn't linger forever. dataset.v guards re-rendering. */
"var spC=$g('livesp'),spL=$g('livesp2');"
/* CURRENT (left): the last EVENT's classification RESULT. Keys on clsSeq, which
 * increments when the ASYNC result lands (seconds after capture) — the old
 * events-count trigger fired at capture time, before iNat replied, so a bird that
 * classified showed a stale "unclassified" and never refreshed. A classified
 * species shows for 1 min and is NOT wiped by an intervening unclassified event;
 * "unclassified" shows only when no species is live. A NEW EVENT blanks it
 * immediately (see below). LAST IDENTIFIED (right): the last real species ID
 * (s.species is sticky on the device), no TTL. (v2.40, retimed v2.53) */
"if(spC){"
/* A NEW EVENT blanks the badge at once (v2.53): while the next bird is being
 * captured and scored, the previous bird's name is stale — better to show
 * nothing for those seconds than the wrong species. evStart increments at
 * CAPTURE time, clsSeq when the result lands, so this clears then refills. */
"if(s.evStart!==g_evStart){g_evStart=s.evStart;"
"spC.classList.remove('on');spC.dataset.v='';g_spAt=0;}"
"if(s.clsSeq!==g_clsSeq){g_clsSeq=s.clsSeq;"
"if(s.spLive&&s.species){var hc='<span class=splbl>current</span><span class=splogo></span>'+esc(s.species)+(s.spConf?' <span class=spc>'+s.spConf+'%<\\/span>':'');"
"spC.classList.remove('uncl');spC.dataset.v=hc;spC.innerHTML=hc;g_spAt=Date.now();"
"spC.classList.add('on');spC.classList.remove('pop');void spC.offsetWidth;spC.classList.add('pop');}"
"else if(!spC.classList.contains('on')||!g_spAt||Date.now()-g_spAt>60000){"
"spC.classList.add('uncl');spC.dataset.v='u';spC.innerHTML='<span class=splbl>current</span>unclassified';g_spAt=Date.now();spC.classList.add('on');}}"
"else if(g_spAt&&Date.now()-g_spAt>60000)spC.classList.remove('on');"
"}"
/* LAST ID links to the frame that scored that ID's PEAK confidence (spFile) —
 * the event's best image, not merely its first frame (v2.53). No spFile (e.g.
 * nothing identified since boot) falls back to plain text. */
"if(spL){if(s.species){var hb='<span class=splbl>last id</span>'+esc(s.species)+(s.spConf?' <span class=spc>'+s.spConf+'%<\\/span>':'');"
"var hl=s.spFile?'<a class=splink href=\"'+esc(s.spFile)+'\" target=_blank rel=noopener onclick=evA(this,event)>'+hb+'<\\/a>':hb;"
"if(spL.dataset.v!==hl){spL.dataset.v=hl;spL.innerHTML=hl;}spL.classList.add('on');}"
"else spL.classList.remove('on');}"
/* The reference photo tracks the LAST ID badge, not the ephemeral CURRENT one:
 * s.species is the last real species the device identified and is sticky, so
 * the photo stays up to compare against instead of vanishing on a 1-min TTL. */
"if(s.species)refShow(s.species,s.spConf);else refHide();"
"var sb=$g('sdbadge');if(sb)sb.classList.toggle('on',s.sdWriteOk===false);"
"updShow(s);"
/* One comparison, every poll: the build this script came from vs the build the
 * device is running now. */
"if(s.version&&typeof UIVER==='string'&&s.version!==UIVER){var ub=$g('uivb');"
"if(ub&&!ub.classList.contains('on')){"
"ub.innerHTML='This page is from firmware '+UIVER+', the box now runs '+s.version"
"+'. Reload to get the current interface.'"
"+'<button onclick=location.reload()>Reload<'+'/button>';"
"ub.classList.add('on');}}"
/* Live-view state lamp, one at a time in priority order (v2.54, +fastbird v2.56):
 *   RED  DETECTING          — frames being captured (motion)
 *   RED  FASTBIRD DETECTION — slow frames failed, fast-burst backup being scored
 *   YELLOW CLASSIFYING      — iNat scoring the normal frames
 * Motion wins over fastbird wins over classify, so exactly one lamp shows. */
"var db=$g('detbadge'),cb=$g('clsbadge'),fb=$g('fbbadge'),lw=$g('liveWrap');"
"var onFast=!!s.fastBird&&!s.motion;"
"var busyCls=!!s.clsBusy&&!s.motion&&!onFast;"
"if(db)db.classList.toggle('on',!!s.motion);"
"if(fb)fb.classList.toggle('on',onFast);"
"if(cb)cb.classList.toggle('on',busyCls);"
"if(lw){lw.classList.toggle('det',!!s.motion);lw.classList.toggle('fb',onFast);lw.classList.toggle('cls',busyCls);}"
"if(s.quarantineS>0){var pb=$g('pausebadge');"
"if(pb){pb.innerHTML='\\u23F3 BOOT QUARANTINE '+s.quarantineS+'s';pb.classList.add('on');}}"
"else if(typeof s.detect!=='undefined')detApply(!!s.detect);"
/* Post-event cool-down countdown (v2.57): shown only while > 0. */
"var cd=$g('cdbadge');"
"if(cd){if(s.cooldownS>0){cd.innerHTML='\\u23F2 COOL-DOWN '+s.cooldownS+'s';cd.classList.add('on');}"
"else cd.classList.remove('on');}"
/* Backlog badge (v3.18). Deliberately the same if/else shape as the cool-down
 * badge above rather than a ternary chain: this file's whole UI is one inline
 * script, and an unbalanced paren here kills every handler on the page. */
"var qb=$g('qbadge');"
"if(qb){if(s.clsQ>0){qb.innerHTML='\u2261 QUEUE '+s.clsQ+' / '+s.clsQMax;"
"qb.classList.add('on');qb.classList.toggle('warn',s.clsQ>=s.clsQMax-4);}"
"else qb.classList.remove('on');}"
"var lm=$g('livemsg');"
"if(lm&&lm.classList.contains('on')&&s.streamUsed<s.streamMax)liveRetry();"   /* slot freed — reconnect */
/* Live-view stall watchdog (v2.98). The UI could detect a stream that FAILED
 * but not one that ENDED: stream_task leaves its loop on a camera recovery
 * (camera_grab returns NULL at once while s_recovering), on the 5 s
 * SO_SNDTIMEO, or on any send error, and then sends the terminating zero-length
 * chunk — a CLEAN end of the multipart response, which fires no onerror. So
 * liveErr() never ran, 'livemsg' never went 'on', and the slot-freed reconnect
 * above (gated on exactly that) never fired: the img held its last frame until
 * the operator reloaded the page. Both detectors below require g_liveN>0, i.e.
 * this connection has already delivered a frame, so a request still being
 * established cannot trip them.
 *   1. streamUsed===0 — server-side proof no stream task is alive. Browser-
 *      independent, and the one that catches the reported failure.
 *   2. No part for 10 s while parts were previously arriving. Gated on
 *      g_liveMulti so a browser that fires 'load' only once per connection
 *      never enters a reconnect loop against a perfectly healthy stream. 10 s
 *      is ~9 frames of margin at the .199 unit's measured 0.94 fps (UXGA). */
"var lvp=$g('livep'),lvi=$g('live');"
"if(lvp&&lvp.classList.contains('on')&&lvi&&lvi.src.indexOf('/stream')>=0&&g_liveN>0){"
"if(s.streamUsed===0)liveRetry();"
"else if(g_liveMulti&&Date.now()-g_liveAt>10000)liveRetry();}"
"}).catch(()=>{});}refInit();tick();setInterval(tick,2000);"
/* Fast per-trigger motion border: poll the tiny /api/motion ~2Hz while the live
 * tab is open; a rising trigger count flashes a red frame border for 1s. */
"var g_motN=-1,g_clsSeq=-1,g_evStart=-1,g_spAt=0;"   /* g_clsSeq: last classification-result seq shown in the Current badge; g_evStart: last capture-time event seq (blanks the badge); g_spAt: its shown-at (1-min TTL) */
"function motGrid(){var g=$g('motgrid');if(!g)return null;"
"if(g.children.length!==64){g.innerHTML='';"
"for(var c=0;c<64;c++){var d=document.createElement('div');d.className='mcell';g.appendChild(d);}}return g;}"
"function motClear(){var g=$g('motgrid');if(g)for(var c=0;c<g.children.length;c++)g.children[c].className='mcell';}"
"function motTick(){var lp=$g('livep');if(!lp||!lp.classList.contains('on'))return;"
"fetch('/api/motion').then(r=>r.json()).then(function(m){"
"if(g_motN<0){g_motN=m.n;return;}"           /* baseline on first poll — don't flash stale */
"if(m.n>g_motN){g_motN=m.n;motFlash(m.c);}"
"}).catch(function(){});}"
/* Border flash (whole frame) + highlight the exact 8x8 cells that fired, for 1s. */
"function motFlash(cells){var lw=$g('liveWrap');if(!lw)return;lw.classList.add('mot');"
"var g=motGrid();if(g&&cells&&cells.length===64)"
"for(var c=0;c<64;c++)g.children[c].className=(cells[c]==='1'?'mcell hit':'mcell');"
"clearTimeout(window._motT);window._motT=setTimeout(function(){lw.classList.remove('mot');motClear();},1000);}"
"setInterval(motTick,500);"
/* Stream-liveness bookkeeping (v2.98). g_liveAt is stamped on every delivered
 * part, g_liveN counts them on the CURRENT connection, and g_liveMulti records
 * that this browser fires `load` per multipart part at all — see the watchdog
 * in tick(). liveArm() resets the pair whenever a new /stream request is
 * issued, so a connection that has not yet produced a frame can never be
 * mistaken for one that stalled. */
"var g_liveAt=0,g_liveN=0,g_liveMulti=false;"
"function liveArm(){g_liveN=0;g_liveAt=Date.now();}"
"function liveOk(){var m=$g('livemsg');if(m)m.classList.remove('on');"
"g_liveN++;if(g_liveN>1)g_liveMulti=true;g_liveAt=Date.now();}"
"function liveErr(){var lv=$g('live');if(!lv||lv.src.indexOf('/stream')<0)return;"   /* src cleared on tab switch — ignore */
"var m=$g('livemsg');if(!m)return;m.classList.add('on');m.innerHTML='\\u23F3 connecting\\u2026';"
"fetch('/api/status').then(r=>r.json()).then(function(s){var rb='<br><button onclick=\"liveRetry()\">Retry</button>';"
"if(s.streamUsed>=s.streamMax)m.innerHTML='\\uD83D\\uDCF5 Live view busy<div class=lms>All '+s.streamMax+' stream slots are in use by other viewers. It will reconnect automatically when one frees.</div>'+rb;"
"else if(s.camAsleep)m.innerHTML='\\uD83C\\uDF19 Night mode<div class=lms>The camera is asleep for the night. It wakes when it gets light.</div>'+rb;"
"else m.innerHTML='\\u26A0\\uFE0F No video<div class=lms>Camera stream unavailable.</div>'+rb;"
"}).catch(function(){m.innerHTML='\\u26A0\\uFE0F No connection to the device<br><button onclick=\"liveRetry()\">Retry</button>';});}"
"function liveRetry(){if(window.g_hot||window.g_asleep)return;var lv=$g('live');if(!lv)return;liveArm();lv.src=streamUrl()+(g_fps?'&':'?')+'t='+Date.now();}"
"var g_fps=0;"   /* stream rate cap from the Live view selector, 0 = full (v3.88) */
"function streamUrl(){return '/stream'+(g_fps?'?fps='+g_fps:'');}"
"function lvFpsCommit(){var s=$g('lvFps');g_fps=s?(parseInt(s.value,10)||0):0;var lv=$g('live');if(lv){liveArm();lv.src=streamUrl()+(g_fps?'&':'?')+'t='+Date.now();}}"
"function detApply(en){var b=$g('detBtn');if(b){b.dataset.on=en?'1':'0';"
"b.innerHTML=en?'\\u23F8 Disable detection':'\\u25B6 Enable detection';"
"b.classList.toggle('off',!en);}"
"var pb=$g('pausebadge');if(pb){pb.innerHTML='\\u23F8 DETECTION OFF';pb.classList.toggle('on',!en);}}"
"function detToggle(){var b=$g('detBtn');var on=b.dataset.on==='1';b.disabled=true;"
"fetch('/api/detect',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'enabled='+(on?'0':'1')}).then(r=>r.json()).then(o=>{"
"b.disabled=false;detApply(!!o.enabled);})"
".catch(()=>{b.disabled=false;});}"
"function setTime(cb){fetch('/api/time',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'epoch='+Math.floor(Date.now()/1000)}).then(function(){cb&&cb();},function(){cb&&cb();});}"
"setTime();"
"function snap(){setTime(function(){fetch('/api/capture',{method:'POST'}).then(r=>r.json())"
".then(o=>{alert(o.path?('Saved '+o.path):JSON.stringify(o));}).catch(()=>alert('failed'));});}"
/* Scale needed for a w x h box, rotated by t, to still be fully covered by the
 * image inside it — i.e. no black corners. The rotated frame's bounding box is
 * (w|cos|+h|sin|) x (w|sin|+h|cos|); take whichever axis falls short. Exact at
 * every angle, so 90 deg on the 4:3 live pane lands on 1.3333 by itself and
 * matches what the old hardcoded r1/r3 classes did. */
"function coverScale(t,w,h){if(!w||!h)return 1;"
"var r=t*Math.PI/180,c=Math.abs(Math.cos(r)),s=Math.abs(Math.sin(r));"
"return Math.max((w*c+h*s)/w,(w*s+h*c)/h);}"
/* One transform for every image view. Writes CSS variables on <body>, so it
 * also restyles thumbnails that are already on screen, with no re-render. */
/* Rotation only since v2.89 — the sensor owns both mirrors, so mirroring must
 * NOT be re-applied here or it would cancel back out. Takes no mirror args at
 * all rather than ignoring them, so a stale call site fails loudly. */
"function applyView(deg){"
"deg=((+deg||0)%360+360)%360;"
/* The sensor already did exactly 180 in hardware (hmirror+vflip) — rotating
 * again here would cancel back to upright. Only 90/270 is ours. */
"var css=(deg===180)?0:deg;"
"var b=document.body.style;"
"b.setProperty('--vrot',css+'deg');"
"var w=$g('liveWrap');"
"b.setProperty('--vscale',coverScale(css,w?w.clientWidth:16,w?w.clientHeight:12));"
"b.setProperty('--gscale',coverScale(css,16,9));"
"}"
/* Kept as the name the rest of the UI already calls (settings load, tab sync). */
"function applyRot(v){applyView(v);}"
/* Snap to a quarter turn. Load-bearing on LOAD: a box that stored a free angle
 * under v2.83 (say 3) would otherwise set a <select> to a value it has no option
 * for, which blanks the control and reads as "no rotation set". */
"function q90(v){return ((Math.round((+v||0)/90)*90)%360+360)%360;}"
"function lvSyncView(){var d=q90($g('lvRot').value);"
"applyView(d);}"
"function lvRotStep(d){$g('lvRot').value=q90(q90($g('lvRot').value)+d);lvRotCommit();}"
"function lvRotCommit(){var v=q90($g('lvRot').value);"
"$g('lvRot').value=v;"
"var mh=$g('lvMirH').checked?1:0,mv=$g('lvMirV').checked?1:0;"
"applyView(v);"
"if($g('stRot')){$g('stRot').value=v;$g('stMirH').checked=!!mh;$g('stMirV').checked=!!mv;}"
"fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'rot='+v+'&mirh='+mh+'&mirv='+mv});}"
/* The live pane's cover factor depends on its rendered size, which changes with
 * the viewport — recompute on resize or a rotated view develops black corners. */
"addEventListener('resize',function(){if($g('lvRot'))lvSyncView();});"
"var g_zone=[];"
/* UI language (v2.72 Phase 1): g_settings.lang drives the WHOLE HMI, not just
 * species names. LANGC maps the lang enum to a column code in /i18n.txt
 * (main/i18n.txt — the editable EN-master cross-reference, embedded at build).
 * applyLang() walks every STATIC text node once at boot and swaps exact
 * matches; a missing entry silently stays English. Emoji-prefixed buttons are
 * matched on the text after the first token, so keys carry no emoji. Dynamic
 * strings (status lines, confirm dialogs) are Phase 3. */
"var g_i18n=null,g_lang=0,LANGC=['en','no'];"
"function i18nLoad(cb){if(g_lang<1||g_lang>=LANGC.length){cb&&cb();return;}"
"fetch('/i18n.txt').then(r=>r.text()).then(function(t){"
"var code=LANGC[g_lang],col=-1,m={};"
"t.split('\\n').forEach(function(ln){ln=ln.replace(/\\r$/,'');"
"if(!ln)return;"
"if(ln[0]==='#'){if(ln.indexOf('#cols')===0)col=ln.split('\\t').indexOf(code);return;}"
"var f=ln.split('\\t');if(col>0&&f[col])m[f[0]]=f[col];});"
"g_i18n=m;cb&&cb();}).catch(function(){cb&&cb();});}"
"function tX(t){if(g_i18n[t])return g_i18n[t];"
"var sp=t.indexOf(' ');if(sp>0){var r=t.slice(sp+1);if(g_i18n[r])return t.slice(0,sp+1)+g_i18n[r];}"
"return null;}"
"function applyLang(){if(!g_i18n)return;"
"(function w(n){if(n.nodeType===3){var v=n.nodeValue,t=v.trim();"
"if(t){var r=tX(t);if(r!==null)n.nodeValue=v.replace(t,r);}}"
"else if(n.nodeType===1&&n.tagName!=='SCRIPT'&&n.tagName!=='STYLE'){"
"for(var c=n.firstChild;c;c=c.nextSibling)w(c);}})(document.body);"
"document.querySelectorAll('[placeholder],[title]').forEach(function(e){"
"if(e.placeholder&&g_i18n[e.placeholder])e.placeholder=g_i18n[e.placeholder];"
"var ti=e.getAttribute('title');if(ti&&g_i18n[ti])e.setAttribute('title',g_i18n[ti]);});}"
"function loadRot(){fetch('/api/settings').then(r=>r.json()).then(function(c){"
"$g('lvRot').value=q90(c.rot);"
"$g('lvMirH').checked=!!c.mirh;$g('lvMirV').checked=!!c.mirv;"
"applyView(q90(c.rot));"
"if(c.zone&&c.zone.length===64)g_zone=c.zone.split('').map(function(x){return x==='1';});"
"if(g_zoneEditing)zoneBuild();"
"if(c.lang!=null&&c.lang!==g_lang){g_lang=c.lang;i18nLoad(applyLang);}"
"}).catch(()=>{});}"
"loadRot();"
"var g_zoneEditing=false;"
"function zoneBuild(){var z=$g('zone');z.innerHTML='';"
"for(var c=0;c<64;c++){var d=document.createElement('div');d.className='zcell';"
"d.dataset.c=c;d.onclick=zoneTap;z.appendChild(d);}zoneRender();}"
"function zoneRender(){var cells=$g('zone').children;"
"for(var c=0;c<64;c++)cells[c].className='zcell '+(g_zone[c]!==false?'inz':'off');}"
"function zoneTap(e){var c=+e.target.dataset.c;g_zone[c]=(g_zone[c]===false);zoneRender();}"
"function zoneAll(v){for(var c=0;c<64;c++)g_zone[c]=!!v;zoneRender();}"
"function zoneEdit(on){g_zoneEditing=on;"
"$g('zone').classList.toggle('on',on);$g('zbar').classList.toggle('on',on);"
"$g('zoneBtn').style.display=on?'none':'';"
"if(on){if(g_zone.length!==64){g_zone=[];for(var c=0;c<64;c++)g_zone[c]=true;}zoneBuild();}"
"else{loadRot();}}"   /* reload authoritative zone, discarding unsaved edits */
"function zoneSave(){var s='';for(var c=0;c<64;c++)s+=(g_zone[c]!==false?'1':'0');"
"$g('zsts').textContent='saving\\u2026';"
"fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'zone='+s})"
".then(r=>r.json()).then(function(o){$g('zsts').textContent=o.ok?'Saved \\u2713':'Save failed';"
"g_zoneEditing=false;setTimeout(function(){$g('zsts').textContent='';"
"$g('zone').classList.remove('on');$g('zbar').classList.remove('on');"
"$g('zoneBtn').style.display='';},900);})"
".catch(function(){$g('zsts').textContent='Save failed';});}"
"function loadDays(){"
"fetch('/api/settings').then(r=>r.json()).then(function(c){g_conf=c.conf;if(g_gfilter==='near')applyFilter();}).catch(()=>{});"
"fetch('/api/days').then(r=>r.json()).then(a=>{"
"a.sort((x,y)=>y.d.localeCompare(x.d));"
"var s=document.getElementById('day');var prev=s.value;s.innerHTML='';"
"a.forEach(o=>{var op=document.createElement('option');op.value=o.d;"
"op.textContent=o.d+' ('+o.n+')';s.appendChild(op);});"
"if(prev&&[...s.options].some(o=>o.value===prev))s.value=prev;"
"if(a.length)loadDay();else{document.getElementById('grid').innerHTML='';"
"g_tally=null;document.getElementById('gsts').textContent='no captures yet';}});}"
"function esc(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/\"/g,'&quot;');}"
"function loadDay(){var d=$g('day').value;if(!d)return;"
"fetch('/api/events?date='+d).then(r=>r.json()).then(a=>{"
"a.sort((x,y)=>y.f.localeCompare(x.f));"
/* Display-propagation: a motion event labels only its trigger frame, so a
 * visit's follow-up frames land 'unclassified'. For DISPLAY only, carry the
 * visit's label forward onto consecutive unclassified frames within GPGAP
 * seconds, so a bird's burst reads as the bird instead of a wall of
 * 'unclassified'. The real st (and the visit log / stats) is never changed;
 * o.prop just marks a tile whose label is inherited, not independently found. */
"(function(){var GPGAP=15;function gts(f){var m=f.match(/(\\d{4})-(\\d\\d)-(\\d\\d)_(\\d\\d)-(\\d\\d)-(\\d\\d)-(\\d{3})/);return m?Date.UTC(+m[1],+m[2]-1,+m[3],+m[4],+m[5],+m[6])/1000+ +m[7]/1000:null;}"
"var an=0,asp='',apc=0,at=null;a.slice().reverse().forEach(function(o){var t=gts(o.f),st=o.st||0;"
"if(st>=1&&st<=4){an=st;asp=o.sp||'';apc=o.pct;at=t;}"
"else if(st===0){if(an&&at!=null&&t!=null&&(t-at)<=GPGAP){o.prop=1;o.pst=an;o.psp=asp;o.ppct=apc;at=t;}else{an=0;at=null;}}"
"else{an=0;at=null;}});})();"
"var nC=a.filter(o=>o.st===1).length,nF=a.filter(o=>o.st===2).length,nB=a.filter(o=>o.st===3).length,nX=a.filter(o=>o.st===4).length,nO=a.filter(o=>o.st===5).length,nU=a.filter(o=>o.st===6).length;"
"g_tally={n:a.length,nF:nF,nC:nC,nB:nB,nX:nX,nO:nO,nU:nU};"
"var g=$g('grid');g.innerHTML='';"
"a.forEach(o=>{var p='/captures/'+d+'/'+o.f;var st=o.st||0;var nm=o.sp||'';var pc=' '+(o.pct||0)+'%';"
"var prop=(st===0&&!!o.prop);var pnm=o.psp||'';"
"var div=document.createElement('div');div.className='gitem';div.dataset.st=st;div.dataset.sp=nm;div.dataset.f=o.f;div.dataset.pct=(o.pct==null?-1:o.pct);"
"div.dataset.prop=prop?'1':'';div.dataset.psp=pnm;div.dataset.pst=(o.pst||0);"
"var bcl=st===2?'gconf':st===1?'gcls':st===3?'gnb':st===4?'gnbc':st===5?'goth':st===6?'gunk':'gunc';"
"var btxt=st===2?('\\u2713 '+esc(nm)):st===4?('\\u2713 '+esc(nm||'no bird')):st===5?'\\u2713 not a bird':st===6?'\\u2713 unknown bird':st===1?(esc(nm)+pc):st===3?(esc(nm)+pc):(nm?esc(nm):'unclassified');"
"var bttl=st===2?(esc(nm)+' \\u2013 confirmed'):st===4?(esc(nm||'no bird')+' \\u2013 no bird (confirmed)'):st===5?'other / not a bird \\u2013 hard negative':st===6?'unknown / bad bird \\u2013 excluded from training':st===1?(esc(nm)+pc+' \\u2013 classified'):st===3?(esc(nm)+pc+' \\u2013 no bird (model \\u2013 review)'):'unclassified';"
"if(prop){bcl='gprop';btxt='\\u2248 '+esc(pnm);bttl=esc(pnm)+' \\u2013 same visit (inherited label, not independently classified)';}"
"var sc=o.src||0;"   /* provenance: 1 nordic, 2 Claude, 3 iNat, 4 Gemini */
"var snm=sc===1?'nordic model':sc===2?'Claude':sc===3?'iNat':sc===4?'Gemini':sc===5?'iNaturalist CV':'';"
"var slt=sc===1?'N':sc===2?'C':sc===3?'I':sc===4?'G':sc===5?'V':'';"
"var sbg=sc?(' <span style=\"opacity:.6;font-size:9px\" title=\"labelled by '+snm+'\">['+slt+']</span>'):'';"
"var bdg='<div class=\"glabel '+bcl+'\" title=\"'+bttl+'\">'+btxt+sbg+'</div>';"
"var cfb=st===1?('<button class=\"gidbtn gcfb\" title=\"confirm this species\" data-d=\"'+d+'\" data-f=\"'+esc(o.f)+'\" onclick=\"confirmSp(this)\">\\u2713</button>')"
":st===3?('<button class=\"gidbtn gcfb\" title=\"confirm: no bird\" data-d=\"'+d+'\" data-f=\"'+esc(o.f)+'\" onclick=\"confirmNoBird(this)\">\\u2713</button>'):'';"
"div.innerHTML=bdg+'<input type=\"checkbox\" class=\"gchk\" data-f=\"'+esc(o.f)+'\" "
"title=\"shift-click to select the whole range\" "
"onclick=\"gChkClick(event,this)\" onchange=\"gSelSync(this)\">"
"<a href=\"'+p+'\" target=\"_blank\" onclick=evA(this,event)><img loading=\"lazy\" src=\"'+p+'\"></a>"
"<div class=\"gmeta\"><span>'+o.f+'</span>"
"<span><button class=\"gidbtn\" title=\"open full image (new tab)\" "
"onclick=\"openFull(\\''+p+'\\')\">&#128065;</button>"
"<button class=\"gidbtn\" title=\"identify bird with iNaturalist\" "
"onclick=\"idBird(this,\\''+d+'\\',\\''+o.f+'\\')\">&#128269;</button>"
"<button class=\"gidbtn\" title=\"identify bird with the cloud classifier\" "
"onclick=\"cldBird(this,\\''+d+'\\',\\''+o.f+'\\')\">&#10024;</button>'+cfb+'"
"<button class=\"gidbtn\" title=\"set/correct species\" data-d=\"'+d+'\" "
"data-f=\"'+esc(o.f)+'\" data-sp=\"'+esc(nm)+'\" onclick=\"reLabel(this)\">&#9998;</button>"
"<button class=\"gidbtn gcpl\" data-d=\"'+d+'\" data-f=\"'+esc(o.f)+'\" "
"onclick=\"copyLast(this)\"'+(g_lastSp?' title=\"copy last: '+esc(g_lastSp.d)+'\"':' title=\"copy last species (label one first)\" disabled')+'>&#128203;</button>"
"<button title=\"delete\" onclick=\"del(\\''+p+'\\')\">&#10060;</button></span></div>';"
"g.appendChild(div);});gSelSync();fillSpecFilter();applyFilter();});}"
"var g_gfilter='all',g_tally=null,g_nbBound=false,g_conf=17,g_lastSp=null,g_selAnchor=null;"
/* Aligned label/value table + optional hint line, instead of a run-on sentence
 * that wrapped one word per line in the toolbar column. */
"function renderTally(vis){var t=g_tally;var el=$g('gsts');if(!t){el.textContent='';return;}"
"var rows=[['captures',t.n],['confirmed',t.nF],['classified',t.nC],['no bird',t.nB]];"
"if(t.nX)rows.push(['conf. no-bird',t.nX]);"
"if(t.nO)rows.push(['other',t.nO]);"
"if(t.nU)rows.push(['unknown',t.nU]);"
"if(g_gfilter!=='all')rows.push(['shown',vis]);"
"var h='<table class=\"gtallytab\">';"
"rows.forEach(function(r){h+='<tr><td class=\"gtl\">'+r[0]+'</td><td class=\"gtv\">'+r[1]+'</td></tr>';});"
"h+='</table>';"
"var hint=g_gfilter==='unc'?'double-click a tile = no bird':"
"g_gfilter==='near'?('top guess '+(g_conf-5)+'\\u2013'+(g_conf-1)+'% \\u2013 just under the '+g_conf+'% threshold \\u00b7 double-click = no bird'):'';"
"if(hint)h+='<div class=\"gthint\">'+hint+'</div>';"
"el.innerHTML=h;}"
/* Populate the confirmed-species sub-filter from the confirmed (st===2) tiles
 * on the loaded day; keep the current pick if it's still present. */
"function fillSpecFilter(){var sf=$g('gspecf');var cur=sf.value;var set={};"
"[...document.querySelectorAll('#grid .gitem')].forEach(function(it){"
"if(+(it.dataset.st||0)===2){var s=it.dataset.sp||'';if(s)set[s]=1;}});"
"var names=Object.keys(set).sort(function(a,b){return a.localeCompare(b);});"
"sf.innerHTML='<option value=\"\">All species</option>';"
"names.forEach(function(s){var o=document.createElement('option');o.value=s;o.textContent=s;sf.appendChild(o);});"
"sf.value=(cur&&names.indexOf(cur)>=0)?cur:'';}"
"function setFilter(v){g_gfilter=v;$g('grid').classList.toggle('nbmode',v==='unc'||v==='near');"
"var sf=$g('gspecf');if(v==='conf'){fillSpecFilter();sf.style.display='';}else{sf.style.display='none';sf.value='';}"
"applyFilter();}"
"function applyFilter(){var items=[...document.querySelectorAll('#grid .gitem')],vis=0,lo=g_conf-5;"
"var spv=g_gfilter==='conf'?$g('gspecf').value:'';"
"items.forEach(function(it){var st=+(it.dataset.st||0),p=+(it.dataset.pct);"
"var prop=it.dataset.prop==='1',pst=+(it.dataset.pst||0),esp=prop?(it.dataset.psp||''):it.dataset.sp;"
"var near=st===0&&!prop&&p>=lo&&p<g_conf;"   /* top-1 within 5% below the ID threshold */
"var show=g_gfilter==='all'||(g_gfilter==='cls'&&(st===1||(prop&&pst===1)))||(g_gfilter==='conf'&&(st===2||(prop&&pst===2))&&(spv===''||esp===spv))||(g_gfilter==='nb'&&(st===3||(prop&&pst===3)))||(g_gfilter==='cnb'&&(st===4||(prop&&pst===4)))||(g_gfilter==='oth'&&st===5)||(g_gfilter==='unk'&&st===6)||(g_gfilter==='unc'&&st===0&&!prop)||(g_gfilter==='near'&&near);"
"it.style.display=show?'':'none';"
"if(show){vis++;}else{var cb=it.querySelector('.gchk');if(cb&&cb.checked){cb.checked=false;it.classList.remove('sel');}}});"
"renderTally(vis);gSelSync();}"
"function confirmSp(btn){var d=btn.dataset.d,f=btn.dataset.f,it=btn.closest('.gitem');btn.disabled=true;"
"fetch('/api/confirm',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&f='+encodeURIComponent(f)})"
".then(r=>r.json()).then(o=>{if(o.ok){var b=it.querySelector('.glabel');var nm=it.dataset.sp||'';"
"if(b){b.className='glabel gconf';b.textContent='\\u2713 '+nm;b.title=nm+' \\u2013 confirmed';}"
"it.dataset.st=2;btn.remove();applyFilter();}else{btn.disabled=false;alert(o.error||'Nothing to confirm');}})"
".catch(()=>{btn.disabled=false;});}"
"function markNoBird(d,f,it,btn){if(btn)btn.disabled=true;"
"fetch('/api/relabel',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&f='+encodeURIComponent(f)+'&c='+encodeURIComponent('no bird')+'&l='})"
".then(r=>r.json()).then(o=>{if(o.ok){var b=it.querySelector('.glabel');var nm=it.dataset.sp||'no bird';"
"if(!b){b=document.createElement('div');b.className='glabel';it.insertBefore(b,it.firstChild);}"
"b.className='glabel gnbc';b.textContent='\\u2713 '+nm;b.title=nm+' \\u2013 no bird (confirmed)';"
"it.dataset.st=4;var cb=it.querySelector('.gcfb');if(cb)cb.remove();applyFilter();}"
"else if(btn){btn.disabled=false;alert(o.error||'Failed');}}).catch(()=>{if(btn)btn.disabled=false;});}"
"function confirmNoBird(btn){markNoBird(btn.dataset.d,btn.dataset.f,btn.closest('.gitem'),btn);}"
"function nbDbl(e){var g=$g('grid');if(!g.classList.contains('nbmode'))return;"
"if(e.target.closest('button,input,.grl'))return;"
"var it=e.target.closest('.gitem');if(!it||it.dataset.st!=='0')return;"
"e.preventDefault();markNoBird($g('day').value,it.dataset.f,it,null);}"
/* Both identify buttons render identically — same reply shape, same
 * confirmed-badge flip on save — so they differ only by endpoint. */
"function idBird(btn,d,f){idRun(btn,d,f,'/api/id-primary');}"
"function cldBird(btn,d,f){idRun(btn,d,f,'/api/cloud-file');}"
"function idRun(btn,d,f,url){var it=btn.closest('.gitem');"
"var out=it.querySelector('.gid');"
"if(!out){out=document.createElement('div');out.className='gid';it.appendChild(out);}"
"out.textContent='\\u2026 identifying';btn.disabled=true;"
"fetch(url+'?date='+encodeURIComponent(d)+'&f='+encodeURIComponent(f))"
".then(r=>r.json()).then(o=>{btn.disabled=false;"
"if(o.error){out.textContent=o.error;return;}"
"var t=(o.top3||[]).filter(x=>x.pct>0).map(x=>esc(x.label)+' '+x.pct+'%').join(', ');"
"out.innerHTML='<b>'+esc(o.species||'?')+'</b> '+(o.confidence||0)+'%'"
"+(o.saved?' \\u2013 saved \\u2713':'')+(t?'<span class=gidt>'+t+'</span>':'');"
"if(o.saved){var bdg=it.querySelector('.glabel');"
"if(!bdg){bdg=document.createElement('div');bdg.className='glabel';it.insertBefore(bdg,it.firstChild);}"
"bdg.className='glabel gconf';bdg.textContent='\\u2713 '+(o.species||'');"
"bdg.title=(o.species||'')+' \\u2013 confirmed';it.dataset.st=2;it.dataset.sp=(o.species||'');"
"var cb=it.querySelector('.gcfb');if(cb)cb.remove();"
/* A confident identify (cloud ✨ or on-device 🔍) that produced a real species
 * seeds the 📋 copy-last fast-path, so a strong Gemini/Claude label on one frame
 * can be one-click applied to its sibling frames. Gated on latin (empty ⇒
 * no-bird/Unidentified, not a species to copy). */
"if(o.latin){g_lastSp={c:o.common||o.species,l:o.latin,d:o.species};refreshCopyLast();}"
"applyFilter();}})"
".catch(()=>{btn.disabled=false;out.textContent='identify failed';});}"
/* Enable + retitle every 📋 copy-last button in place once g_lastSp is set,
 * without a full day reload (idRun updates a single tile; the buttons were
 * rendered disabled at load). */
"function refreshCopyLast(){if(!g_lastSp)return;"
"document.querySelectorAll('.gcpl').forEach(function(b){b.disabled=false;"
"b.title='copy last: '+g_lastSp.d;});}"
"var g_specMap=null;"   /* display name -> {c:common,l:latin}, loaded once */
"function ensureSpecs(cb){if(g_specMap){cb();return;}"
"fetch('/api/labels').then(r=>r.json()).then(function(a){g_specMap={};"
"var dl=$g('speclist');dl.innerHTML='<option value=\"No bird\"><option value=\"Other (not a bird)\"><option value=\"Unknown bird\">'+a.map(o=>'<option value=\"'+esc(o.d)+'\">').join('');"
"g_specMap['No bird']={c:'no bird',l:''};"
"g_specMap['Other (not a bird)']={c:'other',l:''};"
"g_specMap['Unknown bird']={c:'unknown',l:''};"
"a.forEach(o=>{g_specMap[o.d]={c:o.c,l:o.l};});cb();}).catch(()=>{g_specMap={};cb();});}"
"function reLabel(btn){var d=btn.dataset.d,f=btn.dataset.f,cur=btn.dataset.sp;"
"var it=btn.closest('.gitem');var box=it.querySelector('.grl');"
"if(box){box.remove();return;}"   /* toggle closed */
"ensureSpecs(function(){var b=document.createElement('div');b.className='grl';"
"b.innerHTML='<input list=speclist class=rlin placeholder=\"species\\u2026\">"
"<button class=rlok>Save</button>';it.appendChild(b);"
"var inp=b.querySelector('.rlin');inp.value=cur||'';inp.focus();inp.select();"
"b.querySelector('.rlok').onclick=function(){var v=inp.value.trim();if(!v)return;"
"var m=g_specMap[v]||{c:v,l:''};"
"fetch('/api/relabel',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&f='+encodeURIComponent(f)"
"+'&c='+encodeURIComponent(m.c)+'&l='+encodeURIComponent(m.l)})"
".then(r=>r.json()).then(o=>{if(o.ok){g_lastSp={c:m.c,l:m.l,d:v};loadDay();}else alert(o.error||'Relabel failed');})"
".catch(()=>alert('Relabel failed'));};"
"inp.addEventListener('keydown',function(e){if(e.key==='Enter')b.querySelector('.rlok').click();});});}"
/* Apply the last MANUALLY entered species to another tile in one click — the
 * fast path when a run of unclassified frames is all the same bird. Enabled
 * only once a manual relabel has set g_lastSp; updates the tile in place so it
 * leaves the Unclassified/Near filter as you go (§3.4). */
"function copyLast(btn){if(!g_lastSp)return;var d=btn.dataset.d,f=btn.dataset.f,"
"it=btn.closest('.gitem'),m=g_lastSp;btn.disabled=true;"
"fetch('/api/relabel',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&f='+encodeURIComponent(f)"
"+'&c='+encodeURIComponent(m.c)+'&l='+encodeURIComponent(m.l)})"
".then(r=>r.json()).then(o=>{if(o.ok){var b=it.querySelector('.glabel');"
"if(!b){b=document.createElement('div');b.className='glabel';it.insertBefore(b,it.firstChild);}"
"b.className='glabel gconf';b.textContent='\\u2713 '+m.d;b.title=m.d+' \\u2013 confirmed';"
"it.dataset.st=2;it.dataset.sp=m.d;var cb=it.querySelector('.gcfb');if(cb)cb.remove();applyFilter();}"
"else{btn.disabled=false;alert(o.error||'Copy failed');}}).catch(()=>{btn.disabled=false;});}"
"function gChecks(){return [...document.querySelectorAll('#grid .gchk')];}"
"function gVisChecks(){return gChecks().filter(c=>c.closest('.gitem').style.display!=='none');}"
"function gSelSync(cb){if(cb)cb.closest('.gitem').classList.toggle('sel',cb.checked);"
"var n=gChecks().filter(c=>c.checked).length;"
"$g('gselc').textContent=n?(n+' selected'):'';}"
"function gSelAll(){var c=gVisChecks();var on=c.some(x=>!x.checked);"
"c.forEach(x=>{x.checked=on;x.closest('.gitem').classList.toggle('sel',on);});gSelSync();}"
/* Shift-click range select: shift-clicking a checkbox sets every visible tile
 * between the last-clicked (anchor) and this one to this box's new state — the
 * fast way to multiselect a whole burst/region. Runs on click (which carries
 * shiftKey and the already-toggled .checked, unlike change). g_selAnchor is
 * updated on every click; a stale anchor after a reload just yields index -1
 * (no range), so nothing breaks. */
"function gChkClick(e,cb){"
"if(e.shiftKey&&g_selAnchor&&g_selAnchor!==cb){"
"var v=gVisChecks(),i=v.indexOf(g_selAnchor),j=v.indexOf(cb);"
"if(i>=0&&j>=0){var a=Math.min(i,j),b=Math.max(i,j),on=cb.checked;"
"for(var k=a;k<=b;k++){v[k].checked=on;v[k].closest('.gitem').classList.toggle('sel',on);}"
"gSelSync();}}"
"g_selAnchor=cb;}"
/* Sequential POST runner — the ESP32 httpd has only a handful of worker
 * sockets, so bulk label ops go one at a time (never a fan-out of fetches).
 * bodyFn builds the form body per file; cb(okCount) runs when all are done. */
"function gProg(label,done,total){var p=$g('gprog');"
"if(total<=0){p.style.display='none';return;}"
"p.style.display='';var pct=Math.round(done*100/total);"
"$g('gprogfill').style.width=pct+'%';"
"$g('gprogtxt').textContent=label+' \\u2013 '+done+' / '+total+' ('+pct+'%)';}"
"function gSeq(url,fs,bodyFn,cb,label){var i=0,ok=0;label=label||'Working';"
"gProg(label,0,fs.length);(function nxt(){"
"if(i>=fs.length){setTimeout(function(){$g('gprog').style.display='none';},500);cb(ok);return;}"
"fetch(url,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:bodyFn(fs[i])})"
".then(r=>r.json()).then(function(o){if(o&&o.ok)ok++;}).catch(()=>{}).then(function(){i++;gProg(label,i,fs.length);nxt();});})();}"
"function gConfirmSel(){var fs=gChecks().filter(c=>c.checked).map(c=>c.dataset.f);"
"if(!fs.length){alert('No images selected');return;}var d=$g('day').value;"
"if(!confirm('Confirm the model\\u2019s species on '+fs.length+' selected image(s)? "
"Tiles the model classified become confirmed; anything with nothing to confirm is skipped.'))return;"
"gSeq('/api/confirm',fs,function(f){return 'date='+encodeURIComponent(d)+'&f='+encodeURIComponent(f);},"
"function(ok){$g('gselc').textContent=ok+' confirmed';loadDay();},'Confirming');}"
"function gSpecToggle(){var b=$g('gspecbar');if(b.style.display!=='none'){b.style.display='none';return;}"
"ensureSpecs(function(){b.style.display='';$g('gspecsts').textContent='';"
"var inp=$g('gspecin');inp.value='';inp.focus();"
"inp.onkeydown=function(e){if(e.key==='Enter')gSpecApply();};});}"
"function gSpecApply(){var fs=gChecks().filter(c=>c.checked).map(c=>c.dataset.f);"
"if(!fs.length){$g('gspecsts').textContent='no images selected';return;}"
"var v=$g('gspecin').value.trim();if(!v){$g('gspecsts').textContent='enter a species';return;}"
"var d=$g('day').value,m=g_specMap[v]||{c:v,l:''};"
"if(!confirm('Set \\u201c'+v+'\\u201d on '+fs.length+' selected image(s)?'))return;"
"gRelabelBatch(d,m,fs,function(){g_lastSp={c:m.c,l:m.l,d:v};$g('gspecbar').style.display='none';loadDay();});}"
/* Bulk "Set species" posts the whole selection to /api/relabel-batch, which
 * applies one label to many images in a SINGLE CSV rewrite. Chunked so each body
 * stays under the handler's 16 KB cap; the same progress bar drives per chunk.
 * This replaces the old one-relabel-per-image loop (one full CSV rewrite each). */
"function gRelabelBatch(d,m,fs,cb){var CH=300,i=0,tot=fs.length;gProg('Setting species',0,tot);"
"(function nxt(){if(i>=tot){setTimeout(function(){$g('gprog').style.display='none';},500);cb();return;}"
"var chunk=fs.slice(i,i+CH);"
"var body='date='+encodeURIComponent(d)+'&c='+encodeURIComponent(m.c)+'&l='+encodeURIComponent(m.l)"
"+'&files='+chunk.join(',');"
"fetch('/api/relabel-batch',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})"
".then(r=>r.json()).catch(()=>null).then(function(){i+=chunk.length;gProg('Setting species',i,tot);nxt();});})();}"
"function gDelSel(){var d=$g('day').value;"
"var fs=gChecks().filter(c=>c.checked).map(c=>c.dataset.f);"
"if(!fs.length){alert('No images selected');return;}"
"if(!confirm('Delete '+fs.length+' selected image'+(fs.length!==1?'s':'')+'? Cannot be undone.'))return;"
"fetch('/api/captures/delete',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&files='+fs.join(',')})"
".then(r=>r.json()).then(function(o){var n=(o&&o.deleted)||0;"
"if(n<fs.length)alert('Deleted '+n+' of '+fs.length+' \\u2013 reload and delete the rest');"
"loadDays();}).catch(()=>alert('Delete failed'));}"
"function mtLoad(){fetch('/api/days').then(r=>r.json()).then(a=>{"
"a.sort((x,y)=>y.d.localeCompare(x.d));"
"var s=$g('mday');var prev=s.value;s.innerHTML='';"
"a.forEach(o=>{var op=document.createElement('option');op.value=o.d;"
"op.textContent=o.d+' ('+o.n+')';s.appendChild(op);});"
"if(prev&&[...s.options].some(o=>o.value===prev))s.value=prev;"
"$g('mtSts').textContent=a.length?'':'no captures yet';}).catch(()=>{});}"
"function mtDelAll(){var d=$g('mday').value;if(!d)return;"
"if(!confirm('Delete ALL photos in '+d+'? Every image for that day is removed "
"and this cannot be undone. Statistics are separate \\u2014 use the Stats tab\\u2019s "
"Reset Statistics to clear those.'))return;"
"fetch('/api/captures/delete',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&all=1'})"
".then(r=>r.json()).then(o=>{$g('mtSts').textContent='Deleted '+(o.deleted||0)+' photo(s).';mtLoad();})"
".catch(()=>alert('Delete failed'));}"
"function mtWipeDay(){var d=$g('mday').value;if(!d)return;"
"if(!confirm('Wipe '+d+' completely? This deletes every photo AND removes that "
"day\\u2019s entries from the statistics/visit log. Cannot be undone.'))return;"
"fetch('/api/captures/delete',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+'&all=1&stats=1'})"
".then(r=>r.json()).then(o=>{$g('mtSts').textContent='Removed '+(o.deleted||0)+' photo(s) and '"
"+(o.statsRemoved||0)+' log row(s).';mtLoad();}).catch(()=>alert('Wipe failed'));}"
/* Two confirms on purpose. This is the only control in the UI that can make the
 * box unreachable, and the second one asks for the word rather than another OK,
 * so a reflexive double-Enter cannot get through it. */
"function factoryReset(){"
"if(!confirm('Factory reset?\\n\\nThis erases every setting, the saved WiFi network, "
"and the stored iNaturalist login and cloud API keys.\\n\\nThe box will reboot into its "
"BirdBox-Config setup network and will NOT be reachable at this address until you "
"reconnect it to WiFi from a phone at the box.\\n\\nPhotos and the visit log on the SD "
"card are kept.'))return;"
"var a=prompt('Type RESET to confirm:');"
"if(a===null)return;"
"if(a.trim().toUpperCase()!=='RESET'){$g('frSts').textContent='Cancelled.';return;}"
"$g('frSts').textContent='Erasing\\u2026';"
"fetch('/api/factory-reset',{method:'POST'})"
".then(function(){$g('frSts').textContent="
"'Erased \\u2014 rebooting into BirdBox-Config. This page is now dead.';})"
/* The box may drop the socket mid-reboot; that is a success, not a failure. */
".catch(function(){$g('frSts').textContent="
"'Reset sent \\u2014 the box went away, which is expected. Look for BirdBox-Config.';});}"
"function del(p){if(!confirm('Delete '+p.split('/').pop()+'?'))return;"
"fetch(p,{method:'DELETE'}).then(()=>loadDays());}"
/* Open the full capture in a new tab — a per-tile button so it works in the
 * Unclassified/Near filter too, where the image's own link is disabled to keep
 * the double-click = no-bird gesture clean (§3.4). window.open in a click
 * handler is a direct user gesture, so it isn't popup-blocked. */
"function openFull(p){window.open(p,'_blank');}"
/* Visit viewer (v3.19). The frame list comes from /api/event, which derives it
 * from the visit log server-side, so the live view and the Gallery always agree
 * about which frames belong to one visit. Any failure falls back to the old
 * behaviour (raw image in a new tab) rather than leaving a dead click. */
"function evA(a,ev){if(ev&&ev.preventDefault)ev.preventDefault();"
"evOpen(a.getAttribute('href'));return false;}"
"var g_ev=null,g_evi=0;"
"function evClose(){var e=$g('evov');if(e)e.classList.remove('on');g_ev=null;}"
"function evShow(i){if(!g_ev||!g_ev.files.length)return;"
"if(i<0)i=0;if(i>=g_ev.files.length)i=g_ev.files.length-1;g_evi=i;"
"var b=$g('evbig');if(b)b.src='/captures/'+g_ev.date+'/'+g_ev.files[i];"
"var th=document.querySelectorAll('#evstrip .evth');"
"for(var k=0;k<th.length;k++)th[k].classList.toggle('cur',k===i);"
"if(th[i]&&th[i].scrollIntoView)th[i].scrollIntoView({block:'nearest',inline:'nearest'});"
"var c=$g('evcap');if(c)c.textContent=(i+1)+' of '+g_ev.files.length+'  '+g_ev.files[i];}"
"function evOpen(p){if(!p)return;"
"fetch('/api/event?f='+encodeURIComponent(p)).then(r=>r.json()).then(function(j){"
"if(!j||!j.files||!j.files.length){window.open(p,'_blank');return;}"
"g_ev=j;"
/* Show the overlay BEFORE building the strip, and do NOT lazy-load the
 * thumbnails (v3.23). Both halves of that were wrong: the thumbnails were
 * written into a container still at display:none, and a lazy image inside a
 * hidden element has no intersection to compute, so the browser is free to
 * never load it. The result was a viewer that opened with its main frame and an
 * empty thumbnail row. A visit is at most EV_MAX_FRAMES images and typically
 * 5-18, and they are the entire point of this view, so they load eagerly. */
"var o=$g('evov');if(o)o.classList.add('on');"
"var h='';"
"for(var k=0;k<j.files.length;k++)"
"h+='<img class=evth onclick=evShow('+k+') src=/captures/'+j.date+'/'+j.files[k]+'>';"
"var s=$g('evstrip');if(s)s.innerHTML=h;"
"var t=$g('evsp');"
"if(t)t.textContent=(j.sp||'unclassified')+(j.pct?' '+j.pct+'%':'')+' - '+j.files.length+' frame'+(j.files.length===1?'':'s');"
"var want=p.split('/').pop();var idx=j.files.indexOf(want);"
"evShow(idx<0?0:idx);"
"}).catch(function(){window.open(p,'_blank');});}"
/* Own key handler: the species panel's is gated on #spop being visible, so the
 * two never both act on one press. */
"document.addEventListener('keydown',function(ev){"
"var e=$g('evov');if(!e||!e.classList.contains('on'))return;"
"if(ev.key==='Escape')evClose();"
"else if(ev.key==='ArrowLeft'){ev.preventDefault();evShow(g_evi-1);}"
"else if(ev.key==='ArrowRight'){ev.preventDefault();evShow(g_evi+1);}});"
"function gRcStart(d,files){fetch('/api/recheck',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'date='+encodeURIComponent(d)+(files?'&files='+files:'')}).then(r=>r.json())"
".then(o=>{if(!o.ok){alert(o.error||'Recheck failed');return;}gRcPoll();})"
".catch(()=>alert('Recheck failed'));}"
"function gRcDay(d){if(!d)return false;"
"if(d==='no-date'){alert('Recheck needs a dated day (rows are matched by timestamp).');return false;}"
"return true;}"
"function gRecheck(){var d=$g('day').value;if(!gRcDay(d))return;"
"if(!confirm('Re-run species ID on all of '+d+'\\u2019s visit-log rows with the "
"current model and settings? Rows are updated in place; user-corrected rows are "
"kept. Takes ~5\\u201310 s per visit.'))return;"
"gRcStart(d,'');}"
"function gRecheckSel(){var d=$g('day').value;if(!gRcDay(d))return;"
"var fs=gChecks().filter(c=>c.checked).map(c=>c.dataset.f);"
"if(!fs.length){alert('No images selected');return;}"
"if(!confirm('Re-run species ID for '+fs.length+' selected photo(s)? A photo with "
"a visit-log row is updated in place; one without (after a stats reset, or a "
"follow-up frame) is ADDED as a new visit row.'))return;"
"gRcStart(d,fs.join(','));}"
"function gRcPoll(){fetch('/api/recheck').then(r=>r.json()).then(function(o){"
"var el=$g('gsts');"
"if(o.busy){el.textContent='Recheck '+o.date+': '+o.done+'/'+o.total+'\\u2026';"
"setTimeout(gRcPoll,2000);}"
"else if(o.date){el.textContent='Recheck '+o.date+' done ('+o.done+'/'+o.total+' row(s))';}"
"});}"
"var g_statScope='day';"   /* 'day' = the sDay dropdown's day (v2.07/v2.69), 'all' = all-time */
/* Selected day as a query suffix: '' = Today (server resolves the date). */
"function sDayQ(){var v=$g('sDay').value;return v?'&date='+v:'';}"
"function sDayLbl(){var v=$g('sDay').value;return v?(' on '+v):' today';}"
"function sDayFill(){var s=$g('sDay');if(s.dataset.f)return;s.dataset.f='1';"
"fetch('/api/days?names=1').then(r=>r.json()).then(a=>{a.sort((x,y)=>y.d.localeCompare(x.d));"
"a.forEach(o=>{var op=document.createElement('option');op.value=o.d;"
"op.textContent=o.d;s.appendChild(op);});}).catch(()=>{delete s.dataset.f;});}"
"function setStatScope(s){g_statScope=s;"
"$g('sDay').style.opacity=s==='day'?'1':'.5';"
"$g('stgAll').style.opacity=s==='all'?'1':'.5';loadStats();}"
/* Sortable species table (v2.79). Rows are cached client-side so re-sorting is
 * instant and costs no request — the aggregate is SD-bound (a few seconds), and
 * sorting must not pay that again. Column keys are the JSON field names:
 * 's' species, 'n' visits, 'first'/'last' the ISO timestamps. */
"var g_spRows=[],g_spSortC='n',g_spSortD=-1;"
"function spCmp(a,b){var c=g_spSortC,d=g_spSortD,x,y;"
"if(c==='n')return (a.n-b.n)*d;"
"if(c==='s'){x=(a.s||'').toLowerCase();y=(b.s||'').toLowerCase();}"
/* first/last: ISO 'YYYY-MM-DDTHH:MM:SS' compares correctly as text. Blank
 * timestamps (pre-v1.51 rows) always sink to the bottom, either direction, so
 * they never masquerade as the earliest or the most recent sighting. */
"else{x=a[c]||'';y=b[c]||'';"
"if(!x&&!y)return 0;if(!x)return 1;if(!y)return -1;}"
"return (x<y?-1:(x>y?1:0))*d;}"
/* Clicking the active column flips direction; a new column starts on its most
 * useful default — names A-Z, counts and dates biggest/newest first. */
"function spSort(c){if(g_spSortC===c){g_spSortD=-g_spSortD;}"
"else{g_spSortC=c;g_spSortD=(c==='s')?1:-1;}spRender();}"
"function spArrow(c){return g_spSortC===c?"
"('<span class=sa>'+(g_spSortD>0?'\\u25b2':'\\u25bc')+'</span>'):'';}"
"function spTh(c,t){return '<th class=sth title=\"Sort by '+t+'\" onclick=\"spSort(\\''"
"+c+'\\')\">'+t+spArrow(c)+'</th>';}"
"function spRender(){var sp=g_spRows.slice().sort(spCmp);"
"$g('sSpecies').innerHTML='<tr>'+spTh('s','Species')+spTh('n','Visits')+"
"spTh('first','First seen')+spTh('last','Last seen')+'</tr>'+"
"sp.map(o=>'<tr style=cursor:pointer onclick=\"spImgs(\\''+encodeURIComponent(o.key)+"
"'\\',\\''+encodeURIComponent(o.s)+'\\')\"><td>'+esc(o.s)+(o.fp?' <span class=fpb>false pos</span>':'')+"
"'</td><td>'+o.n+'</td><td>'+o.first+'</td><td>'+o.last+'</td></tr>').join('');}"
"function loadStats(){sDayFill();"
"var q=g_statScope==='day'?('?scope=day'+sDayQ()):'';"
"Promise.all(['daily','species','hourly'].map(u=>fetch('/api/stats/'+u+q).then(r=>r.json())))"
".then(function(res){var d=res[0],spo=res[1],sp=spo.rows,h=res[2];"
"d.sort((a,b)=>a.d.localeCompare(b.d));d=d.slice(-30);"
"var m=Math.max(1,...d.map(o=>o.n));"
"document.getElementById('sDaily').innerHTML=d.length?d.map(o=>"
"'<div class=srow><span class=lbl>'+o.d+'</span>"
"<div class=sbar style=\"width:'+Math.round(o.n*80/m)+'%\"></div><span>'+o.n+'</span></div>')"
".join(''):'<span class=sts>no visits logged yet</span>';"
"var hm=Math.max(1,...h);"
"document.getElementById('sHourly').innerHTML=h.map((n,i)=>"
"'<div class=hcol title=\"'+i+':00 &mdash; '+n+'\">"
"<div class=hfill style=\"height:'+Math.round(n*100/hm)+'%\"></div>"
"<div class=hlbl>'+(i%3===0?i:'')+'</div></div>').join('');"
"g_spRows=sp;spRender();"
"var birds=sp.filter(o=>!o.fp).reduce((a,o)=>a+o.n,0);"
"var unc=sp.filter(o=>!o.fp&&o.key==='unclassified').reduce((a,o)=>a+o.n,0);"
"document.getElementById('sTotal').textContent='Visits (motion): '+birds+' \\u00b7 classified '+(birds-unc)+' \\u00b7 unclassified '+unc"
"+(g_statScope==='day'?sDayLbl():(spo.since?(' since '+spo.since.replace('T',' ')):' total'))"
"+(spo.falsePos?' \\u00b7 '+spo.falsePos+' false positive(s)':'')+' \\u2014 click a row for its last 10 images';"
"$g('sImgs').innerHTML='';"
"});}"
/* Honours the active Stats scope (v2.68): in the Today view the row click
 * shows that day's images only, matching the table it was clicked in. */
"function spImgs(key,name){var nm=decodeURIComponent(name);var el=$g('sImgs');"
"el.innerHTML='<span class=sts>\\u2026 loading images for '+esc(nm)+'</span>';"
"fetch('/api/stats/images?limit=10&sp='+key+(g_statScope==='day'?'&scope=day'+sDayQ():''))"
".then(r=>r.json()).then(function(a){"
"if(!a.length){el.innerHTML='<span class=sts>No images for '+esc(nm)+'</span>';return;}"
"el.innerHTML='<h3 class=sh>Last '+a.length+' image(s)'+(g_statScope==='day'?sDayLbl():'')+': '+esc(nm)+'</h3>'+"
"'<div class=grid>'+a.map(o=>'<div class=gitem>"
"<a href=\"'+o.f+'\" target=_blank onclick=evA(this,event)><img loading=lazy src=\"'+o.f+'\"></a>"
"<div class=gmeta><span>'+esc((o.t||'').replace('T',' '))+'</span></div></div>').join('')+'</div>';"
"}).catch(()=>{el.innerHTML='<span class=sts>Failed to load images</span>';});}"
"function statsReset(){"
"if(!confirm('Start a new statistics window from now? The daily/species/hourly "
"charts will count only visits from this point on. Nothing is deleted \\u2014 your "
"saved photos, confirmed species and ROIs are all kept.'))return;"
"fetch('/api/stats/reset',{method:'POST'}).then(r=>r.json()).then(function(o){"
"$g('sResetSts').textContent=o.ok?('New window from '+(o.since||'now').replace('T',' ')+' \\u2713'):(o.error||'Reset failed');"
"loadStats();"
"setTimeout(function(){$g('sResetSts').textContent='';},6000);})"
".catch(function(){$g('sResetSts').textContent='Reset failed';});}"
"function setMode(m){var a=m==='adv';document.querySelectorAll('.adv').forEach(function(e){e.style.display=a?'':'none';});$g('advWarn').style.display=a?'block':'none';}"
"function tabMenuSet(ev){ev.stopPropagation();$g('tabStats').classList.remove('open');$g('tabSet').classList.toggle('open');}"
"function setPick(m,ev){ev.stopPropagation();$g('tabSet').classList.remove('open');show('setp',$g('tabSetBtn'));setMode(m);}"
"var g_liveIp='',g_liveMask='',g_liveGw='';"
"function ipLoad(){fetch('/api/ipconfig').then(r=>r.json()).then(c=>{"
"g_liveIp=c.liveIp;g_liveMask=c.liveMask;g_liveGw=c.liveGw;"
"(c.static?document.getElementById('ipStatic'):document.getElementById('ipDhcp')).checked=true;"
"if(c.ip)document.getElementById('ipAddr').value=c.ip;"
"if(c.mask)document.getElementById('ipMask').value=c.mask;"
"if(c.gw)document.getElementById('ipGw').value=c.gw;"
"if(c.dns)document.getElementById('ipDns').value=c.dns;"
"ipModeChange();});}"
"function ipModeChange(){var st=document.getElementById('ipStatic').checked;"
"document.getElementById('ipFields').style.display=st?'block':'none';"
"if(st){"   /* pre-fill empty fields with live values — never clobber typed/saved ones */
"var a=document.getElementById('ipAddr'),m=document.getElementById('ipMask'),"
"g=document.getElementById('ipGw');"
"if(!a.value)a.value=g_liveIp;if(!m.value)m.value=g_liveMask;if(!g.value)g.value=g_liveGw;}}"
"function wfScan(sidId,netsId,stsId){var st=$g(stsId);"
"st.textContent='Scanning\\u2026';$g(netsId).innerHTML='';"
"fetch('/api/scan').then(r=>r.json()).then(function(a){"
"st.textContent=a.length+' network'+(a.length!==1?'s':'')+' found';"
"var c=$g(netsId);"
"a.forEach(function(n){var d=document.createElement('div');d.className='wnet';"
"d.innerHTML='<span>'+n.ssid.replace(/&/g,'&amp;').replace(/</g,'&lt;')+'</span>"
"<span class=sts style=\"margin:0\">'+n.rssi+'dBm'+(n.auth?' &#128274;':'')+'</span>';"
"d.onclick=function(){$g(sidId).value=n.ssid;};"
"c.appendChild(d);});}).catch(function(){st.textContent='Scan failed';});}"
"function wfCfg(){fetch('/api/wificfg').then(r=>r.json()).then(function(c){"
"if(c.txPow)$g('txPow').value=c.txPow;"
"$g('wfConn').textContent='Connected to: '+(c.connected||'\\u2014')"
"+'  \\u2022  IP: '+(c.ip||'\\u2014')"
"+'  \\u2022  Primary: '+(c.primary||'not set')"
"+'  \\u2022  Alt1: '+(c.alt||'not set');}).catch(function(){});}"
"function txPowSave(){var s=$g('txPow'),t=s.options[s.selectedIndex].text,m=$g('txPowSts');"
"m.textContent='Applying...';"
"fetch('/api/wifipower',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'txpow='+s.value})"
".then(r=>r.json()).then(function(o){m.textContent=o.ok?'Applied: '+t:'Not applied';})"
".catch(function(){m.textContent='Not applied: no reply';});}"
"function rebootDev(){if(confirm('Reboot BirdBox?'))"
"fetch('/api/reboot',{method:'POST'}).then(()=>alert('Rebooting\\u2026'));}"
"function $g(i){return document.getElementById(i)}"
"var g_savedRes=1;"
/* Per-setting info popup content: key -> [title, description, default,
 * alternatives]. Rendered via innerHTML (entities allowed). Defaults are the
 * compiled-in settings.c values — keep them in sync when a default changes. */
"var SINFO={"
"mode:['Placement','Records whether the box is mounted as a nest box or watching a feeder."
" Currently informational only &mdash; it does not change detection or identification behaviour.',"
"'Feeder','Nest box'],"
"sens:['Motion sensitivity','How much of the detection zone must change (as one connected blob)"
" to count as motion: 0 needs ~11% of the zone, 50 needs ~6%, 100 only ~1%. Higher = more"
" sensitive. Scattered wind-blown change (grass, foliage) is ignored &mdash; only the largest"
" connected cluster counts, so a compact bird-sized blob wins over diffuse noise.',"
"'50','0&ndash;100. Lower it if leaves or shadows trigger events; raise it if small birds are missed.'],"
"ccnt:['Frames per event','How many photos one motion event captures. More frames give species ID"
" more chances (at least 2 frames must agree on an iNaturalist result) and a better best shot for"
" the Gallery, at the cost of SD space and a longer busy period per event.',"
"'4','1&ndash;10. 1 disables corroboration; 3&ndash;7 is the useful range.'],"
"civl:['Frame interval','Pause between the frames of one event. Short = a near-burst of the same"
" pose; long = the visit sampled over more seconds, with a better chance of a clear pose but some"
" risk the bird leaves mid-event.',"
"'1000 ms','250&ndash;10000 ms in 250 ms steps.'],"
"cool:['Cool-down between events','After an event finishes, ignore motion for this long, so one"
" long visit does not become dozens of events (and dozens of identification calls).',"
"'120 s','1&ndash;600 s. Raise it on a busy feeder to save SD space and API calls; lower it to"
" catch more distinct visits.'],"
"qtn:['Detection quarantine after boot','After a reboot, ignore motion for this many seconds so the"
" camera&rsquo;s warm-up frames and the not-yet-synced clock (which files captures under"
" <i>no-date</i>) do not create false events.',"
"'60 s','0 disables it; up to 3600 s.'],"
"mount:['Camera mount distance','How far the camera sits from where the birds land. Motion"
" detection throws away any change that spans too much of the 8&times;8 grid, on the assumption"
" that only wind or foliage moves that widely &mdash; but a bird close to the lens covers just"
" as much. This tells it which is which.',"
"'Medium','Close if the bird fills much of the frame (a camera at seed level on a feeding"
" table); Distant if birds appear small. Set this <i>before</i> reaching for sensitivity:"
" raising sensitivity makes clusters <i>bigger</i>, so it makes a close-mount miss worse,"
" not better.'],"
"dzoom:['Zoom species ID to the motion area','Also sends iNaturalist a native-resolution crop"
" centred on the changed-pixel box and keeps whichever scores higher &mdash; whole frame or crop"
" &mdash; so a small or off-centre bird can still be identified. Costs a second iNaturalist call"
" per frame. Saved photos are unaffected; the detection zone is set on the Live tab.',"
"'On','Off. Leaving it on is normally right: the whole frame is always scored first and the"
" crop is only tried when that identifies nothing, so the result can never be worse than with"
" this off. Turn it off only to save time &mdash; the extra call falls on the hardest frames,"
" which are already the slowest.'],"
"fshut:['Reduce motion blur (fast shutter)','When the scene reads dark, fixes the exposure short"
" instead of letting it lengthen &mdash; the main cause of a blurry close or fast-moving bird at"
" dusk or indoors. Only engages in low light (same brightness check as the illuminator), so"
" daylight shots are unaffected; low-light shots come out darker/noisier in exchange for less blur.',"
"'Off','On.'],"
"conf:['Confidence threshold','Minimum confidence for a cloud (Claude/Gemini) identification to be"
" accepted; below it the event stays unidentified rather than risk a wrong label. Also defines the"
" review band the Gallery&rsquo;s &ldquo;Near threshold&rdquo; filter shows.',"
"'30%','15&ndash;95%. Lower admits more (riskier) automatic labels; higher leaves more events for"
" manual review.'],"
"rfilt:['Species set','Norway only restricts identifications to the regional allowlist: a"
" geographically impossible top hit (e.g. Pica hudsonia, the American magpie) is rejected and the"
" best in-region candidate wins instead (e.g. Pica pica).',"
"'Norway only','All species (no region filter) &mdash; use it outside Norway.'],"
"inatcv:['Identify with iNaturalist first','Sends each new motion event to iNaturalist&rsquo;s"
" <b>online</b> Computer Vision model (the one behind the iNat app) as the primary classifier;"
" the cloud provider, if one is selected, only gets the events iNat cannot identify. Free, no"
" per-call fee. Needs the login or a token below, plus WiFi.',"
"'Off (opt-in)','On &mdash; the intended mode; with this off and no cloud provider, new events"
" stay unidentified.'],"
"iuser:['iNaturalist login','With your login stored the box signs in by itself the way a browser"
" does, mints its own session cookie and keeps its ~24 h token fresh indefinitely &mdash; nothing"
" to paste, ever. Press <b>Log in now</b> after saving to test it. iNaturalist has no permanent"
" API key, so this is the recommended setup.',"
"'(not set)','Leave unset and paste the session cookie or a token below instead.'],"
"loc:['Location (nearest capital)','iNaturalist is much more accurate with a location &mdash; it"
" favours species that actually occur near you. Pick the capital nearest the camera. Without it"
" iNat runs vision-only and can suggest birds from the wrong continent at low confidence.',"
"'Oslo, Norway (59.91,10.75)','Any capital in the list, sent as lat,lng with each identification"
" call; or no location (vision-only, weaker results).'],"
"isess:['Session cookie','Manual fallback: paste the <b>_inaturalist_session</b> cookie and the box"
" mints fresh 24 h tokens from it for weeks. Get it after logging in at inaturalist.org: DevTools"
" &rarr; Application &rarr; Cookies &rarr; inaturalist.org &rarr; copy the value. The automatic"
" login produces exactly this for itself. Kept out of the settings export.',"
"'(not set)','Not needed while the stored username/password login works.'],"
"ikey:['iNaturalist API token (JWT)','Manual fallback of last resort: a hand-pasted token from"
" <b>inaturalist.org/users/api_token</b> stops working after ~24 h. The whole"
" <code>{&quot;api_token&quot;:&quot;...&quot;}</code> JSON can be pasted &mdash; the box extracts"
" it. Blank keeps the current token. Kept out of the settings export.',"
"'(not set)','Prefer the stored login or the session cookie &mdash; both outlive it.'],"
"cprov:['Active cloud provider','When iNaturalist cannot identify an event, its best photo goes to"
" this provider and that answer is used instead; if the call fails (no internet, bad key, no"
" credit) the iNaturalist result or <i>Unidentified</i> stands, so nothing is left worse off."
" Each escalated event costs a fraction of a US cent to a couple of cents &mdash; a busy feeder"
" can run to a few dollars a day. Both keys can be stored; this selector picks which one runs,"
" one at a time. Regardless of the selection, the Gallery&rsquo;s &#10024; button asks the cloud"
" about a single photo whenever a key is set.',"
"'Off &mdash; iNaturalist only','Anthropic Claude (Opus 4.8) or Google Gemini (2.5 Flash).'],"
"ckey:['Anthropic API key','Create one at console.anthropic.com/settings/keys. Stored on the device"
" and sent only to api.anthropic.com; never shown again once saved and kept out of the settings"
" export. Blank keeps the current key; the Forget button removes it.',"
"'(not set)','&mdash;'],"
"gkey:['Google Gemini API key','Create one at aistudio.google.com/apikey. Stored on the device and"
" sent only to generativelanguage.googleapis.com; never shown again once saved and kept out of the"
" settings export. Blank keeps the current key; the Forget button removes it.',"
"'(not set)','&mdash;'],"
"gmodel:['Gemini model','Which Gemini model to call. Availability changes with your Google account"
" and as generations retire: if a call 404s, press <b>Test Gemini</b> to list the model ids your"
" key can use, paste one here and Save &mdash; no reflash needed. Lowercase letters, digits, dot"
" and hyphen only.',"
"'gemini-flash-lite-latest (blank field)','Any model id your key can use, e.g. gemini-flash-latest.'],"
"lang:['Language','Language for the whole interface: species names, tabs, labels, buttons and"
" help text (reload the page after saving). Translations come from the editable cross-reference"
" file main/i18n.txt in the firmware source; any string without a translation stays English."
" The scientific (Latin) species name is always shown too.',"
"'Norsk (Norwegian)','English.'],"
"cap:['SD retention cap','When the card fills past this level, the oldest day folders are deleted"
" to make room, so the box never stops recording for lack of space.',"
"'80%','50&ndash;95%.'],"
"qual:['Stream / capture JPEG quality','JPEG compression for the live stream and saved photos."
" Lower numbers mean better quality and bigger files; Best (8) gives species ID the most detail"
" to work with.',"
"'Standard (12)','Best 8, High 10, Standard 12, Low 18, Lowest 25.'],"
"res:['Resolution','Only sizes this camera can actually produce are listed &mdash; a 2 MP OV2640"
" stops at UXGA, a 5 MP OV5640 goes to QSXGA. <b>HD</b> is still the recommendation: bigger frames"
" slow the motion loop, so they trigger less reliably, and the 4:3 and 5:4 sizes see a narrower"
" view than 16:9 HD. Reach for the big ones when the birds are far from a well-lit feeder and you"
" need the pixels more than the reaction time. Takes effect after a reboot.',"
"'HD 1280&times;720','HD up to whatever the fitted sensor supports.'],"
"sharp:['Sharpness','Edge sharpening in the sensor. Helps feather detail on a 5 MP sensor, which is"
" what species ID reads. Only shown when the fitted camera has the control &mdash; the OV2640 has"
" none, and uses Contrast as the nearest lever instead. Applies immediately.',"
"'0','-3 (softest) to +3 (crispest).'],"
"denoise:['Denoise','Sensor noise reduction, 5 MP sensors only. Raise it only in poor light: it"
" smooths away chroma noise, but it smooths feather texture with it, which is exactly the detail"
" species ID depends on. Off is the right default. Applies immediately.',"
"'Off','Off to Maximum.'],"
"focus:['Autofocus','Only OV5640 modules with a movable (VCM) lens can focus &mdash; most camera"
" modules are fixed-focus, where this does nothing however it is set. <b>Continuous</b> lets the"
" sensor hunt on its own; <b>Manual</b> pins the lens at one position, which suits a feeder at a"
" fixed distance far better. <b>Focus now</b> does a single refocus in any mode. Turning this on"
" adds about a second to every camera start.',"
"'Off','Off, Continuous, or Manual 0 (near) to 1023 (far).'],"
"contrast:['Contrast','Sensor contrast. On a camera with no sharpness control (the OV2640) this is"
" the closest lever to it. Applies immediately to the stream and saved photos.',"
"'0','-2 (soft) to +2 (punchy).'],"
"ae:['Brightness (auto-exposure level)','Biases the camera&rsquo;s auto-exposure target darker or"
" brighter. Applies immediately.',"
"'0','-2 (darker) to +2 (brighter).'],"
"rot:['Image rotation','Quarter turns &mdash; 0&deg;, 90&deg; right, 180&deg; or 270&deg; left"
" &mdash; for a camera mounted on its side or upside down. This rotates <b>what you see</b>: the"
" live view and the image thumbnails. <b>Saved photos keep the sensor&rsquo;s own orientation</b>,"
" so rotating here does not re-encode anything. The one exception is exactly 180&deg;, which the"
" camera does itself for free &mdash; at that angle the saved photos are rotated too. Species ID"
" always reads the unrotated frame, so rotation cannot fix a sideways mount for the classifier"
" &mdash; only moving the camera does.',"
"'0&deg;','90/180/270&deg;, plus horizontal and vertical mirroring.'],"
"mir:['Mirroring','Flips the image left-right or top-bottom. Done <b>at the sensor</b>, so unlike"
" 90/270&deg; rotation it also fixes the saved photos and what species ID sees. Useful when the"
" camera looks at the nest through a"
" mirror, or is mounted facing back towards itself.',"
"'off','Horizontal and vertical, independently.'],"
"tz:['Timezone','POSIX timezone used for timestamps, day folders and daily stats; daylight-saving"
" rules are included in each preset.',"
"'Central Europe (Oslo/Berlin)','Presets for UK, Eastern Europe, UTC and US zones; a saved custom"
" value also appears here.'],"
"ntp:['NTP server','Where the clock syncs from at boot. Until the first sync the clock reads ~1970"
" and captures are quarantined or filed under no-date, so a reachable server matters.',"
"'pool.ntp.org','Regional pools, time.cloudflare.com, time.google.com, time.nist.gov, or a custom"
" server.'],"
"ir:['Illuminator LED','Onboard white/reddish illuminator. Auto turns it on when the camera&rsquo;s"
" own frames read dark and off again once bright &mdash; basic night lighting with no separate"
" light sensor. Leave off if it should never light the scene.',"
"'Off','Auto (on during dark hours).'],"
"ha:['Home Assistant reporting','Publishes this box&rsquo;s own diagnostics &mdash; SoC temperature,"
" WiFi signal, free heap and internal RAM, PSRAM, SD space, uptime, capture and motion counts and"
" the last species &mdash; to an MQTT broker every 60 seconds. Home Assistant creates the sensors"
" itself from those messages, so there is no YAML to write. Needs an MQTT broker (the Mosquitto"
" add-on) reachable on the LAN. Nothing is sent anywhere else and nothing leaves your network.',"
"'Off','On. Publishing stops the moment this is turned off, and Home Assistant marks the box"
" unavailable once it stops answering the broker.'],"
"haiv:['Reporting interval','How often the box sends its diagnostics to Home Assistant."
" <b>There is no single right value &mdash; it depends what you use it for.</b> Nothing"
" published here changes meaningfully inside a minute, and the peak and running-total"
" readings (queue high-water, worst frame time, cumulative visits) carry their own extremes,"
" so they lose nothing at all to a slower rate. What a shorter interval buys is finer detail"
" on the values that do move quickly &mdash; the detector cadence and the classification"
" queue. What it costs is a state message every time, and a larger history database in Home"
" Assistant.',"
"'120 s &mdash; fine for watching the box day to day',"
"'30&ndash;600 s. Use 30&ndash;60 while actively diagnosing something, so short spikes are"
" not missed between samples; 300&ndash;600 for long-term monitoring, where the trend matters"
" and the database does not need a point every minute.'],"
"hacred:['Broker credentials','The username and password of the MQTT BROKER &mdash; not your Home"
" Assistant login. Leave both blank for a broker that allows anonymous access. The password is"
" stored in plain text in NVS, like the other stored secrets here: a flash dump reveals it."
" Clearing the broker address and saving forgets the stored username and password.',"
"'(blank)','Any account the broker accepts. Use Check connection after saving to confirm it.'],"
"night:['Night sleep','There are no birds at night, so detection, capture, identification and"
" the illuminator are all wasted effort after dark &mdash; along with the heat they make."
" The box decides from what the CAMERA sees, not from a clock or a sunrise table, so a shaded"
" or north-facing spot works correctly and nothing needs configuring when the seasons change."
" <b>Pause detection</b> also powers the sensor down; the web UI, OTA and Home Assistant stay"
" up, so the box is always reachable. <b>Deep sleep</b> saves far more but leaves the network"
" between checks &mdash; only worth it on battery or solar. Because a paused camera cannot see"
" dawn, the box wakes on a timer to take a reading (see the next setting). If the view is"
" blocked &mdash; snow, a leaf, a bird roosting on the lens &mdash; it wakes by itself after"
" 14 hours rather than sleeping through the day.',"
"'Stay online','Pause detection + camera off, or deep sleep for battery installations.'],"
"nprobe:['Daylight check interval','How often a sleeping box powers the camera up to see"
" whether it is light yet. Each check costs about a second of camera time, so even the"
" shortest setting runs the sensor well under 1% of the night. Dawn takes roughly half an"
" hour, so 10 minutes catches it comfortably; shorten it only if you want the box live"
" earlier, lengthen it to save a little more on battery.',"
"'10 minutes','5, 15 or 30 minutes.']"
"};"
/* i18n Phase 2 (v2.73): popup bodies come from i18n.txt rows keyed
 * '@sinfo:<key>:<field>' (t/d/def/alt) when the active language has them;
 * each field falls back to the English SINFO table independently. */
"function sInfo(k){var i=SINFO[k];if(!i)return;"
"$g('ipDefL').innerHTML='Default:';$g('ipAltL').innerHTML='Alternatives:';"
"var g=g_i18n||{},p='@sinfo:'+k+':';"
"$g('ipT').innerHTML=g[p+'t']||i[0];$g('ipD').innerHTML=g[p+'d']||i[1];"
"$g('ipDef').innerHTML=g[p+'def']||i[2];$g('ipAlt').innerHTML=g[p+'alt']||i[3];"
"$g('ipop').style.display='flex';}"
"function ipClose(){$g('ipop').style.display='none';}"
/* An (i) inside a <label> was TOGGLING THE CHECKBOX it sits next to: clicking
 * anywhere in a label activates its control, and the badge is inside the label
 * so the popup opened and the setting flipped (v3.34). Cancel the default
 * action for any .inf click. This listens on the document in the BUBBLE phase,
 * so each badge inline onclick has already run and still opens its popup;
 * preventDefault only suppresses the label activation, which happens after
 * propagation finishes. One listener covers every badge, Settings and Debug,
 * including ones added later. */
"document.addEventListener('click',function(ev){var t=ev.target;"
"if(t&&t.classList&&t.classList.contains('inf'))ev.preventDefault();});"
/* The Debug tab reuses the Settings info popup, but its two footer rows mean
 * something different there: a diagnostic field has no "default", it has a
 * healthy range and a meaning when it is wrong (v3.32). */
/* Every diagnostic explained where it is read. The long form, with the traps
 * and the reasoning, is docs/TELEMETRY.md; these are the short versions. */
"var DINFO={"
"'Detector':['Detector','How often the detector compares a frame, and whether it is running at all. The frame count is the field to trust: while it climbs the detector is alive, whatever else reads zero. The cadence is what is actually achieved, not what the loop asks for.','about 590 ms per frame at HD, frames always climbing','Frames frozen means detection has stopped and birds are being missed. A rising cadence means something else is taking the processor - a higher camera resolution does this, and so does a busy classifier.'],"
"'Last frame':['Last frame','What the detector saw on its most recent comparison. The cluster is the largest moving blob as a share of the detection zone, and it must beat the threshold to fire. The zone figure is how much of the zone changed overall.','cluster near zero on an empty feeder, above the threshold when a bird lands','Cluster sitting just under the threshold means sensitivity is marginally low. Cluster high with no trigger means the blob was rejected as too large - raise the mount distance rather than the sensitivity.'],"
"'iNaturalist calls':['iNaturalist calls','How many requests the last event actually made. <b>Not the same as frames.</b> A frame is first identified whole; if that yields nothing and the motion-area crop is enabled, the crop is decoded and sent as a SECOND request. So a hard event can make twice the calls it sent frames, and this is the number that explains its time.','a call or two on a clear bird; up to twice the frame count on a hard one','Consistently double the frames means the whole image is rarely identifying anything on its own &mdash; the birds are small or off-centre. That is what the crop is for, but it doubles the time to get it.'],"
"'Classification time':['Classification time','Wall time of the last complete event: reading each frame from the card, one call to the identification service per frame UPLOADED, plus any crop or cloud step. Uploading stops as soon as the verdict is decided, so a clear bird should need only two frames and the uploaded count will be well below the number saved. Both are shown for exactly that reason.','a few seconds per event','High with a normal per-call figure means many frames were sent. High with a high per-call figure means the remote service is slow, which the box cannot fix.'],"
"'iNaturalist response':['iNaturalist response','One round trip to the identification service: upload, match, reply. This is the remote service on its own, with none of our own work mixed in.','1 to 3 seconds','Tens of seconds means the service is having a slow spell. Nothing here will fix it; events simply take longer and the queue grows. Swings of more than tenfold within one day have been measured.'],"
"'Frame read from card':['Frame read from card','How long it took to read one saved frame back off the memory card so it could be identified. Every frame scored pays this, and it is charged to the classification time even though the identification service has nothing to do with it.',"
"'under a few hundred ms for a 110 kB frame',"
"'Over a second per frame means the card is slow, and an eight-frame event then spends longer reading than identifying. A worn or low-grade card is the usual cause.'],"
"'Capture time':['Capture time','How long saving an event blocked the detector. Frames are grabbed and written to the card inside the detection task, so for all of that time no new visit can start.','a few seconds','Tens of seconds is a leading reason birds are missed, because the detector is blind throughout. Fewer follow-up frames reduce it.'],"
"'Classifier handoff':['Classifier handoff','How long the detector waited to hand a finished event to the identifier. It waits only when the queue is completely full, and gives up after 15 seconds.','0 ms','Above zero means the queue filled and detection stalled waiting. At 15000 the event was logged unidentified and that work is gone.'],"
"'Classification queue':['Classification queue','Events waiting to be identified, and the deepest the queue has been since boot. The peak matters because a burst can fill and drain between two glances at this page.','0 to 4 of 16, peak well under 16','A peak approaching the maximum means the next busy spell will start discarding events.'],"
"'Queue drops':['Queue drops','Visits thrown away because the queue stayed full. The photographs are still on the card; the identification never happened.','0, always','Any value above zero is lost work: arrivals outran identification for long enough to overflow the buffer.'],"
"'Last classification':['Last classification','How long the most recent identification took, end to end.','a few seconds','The same figure as Classification time, with the same two possible causes when it is high: more frames sent, or a slow remote service.'],"
"'Camera fault':['Camera fault','Shown only when automatic recovery has given up on the camera.','not shown at all','While shown, no captures are possible and a physical power cycle is required - a soft restart will not clear it.'],"
"'Camera fault self-cleared':['Camera fault self-cleared','The camera recovered on its own after a fault had been declared.','-','Means the fault flag was stale, not that anything is wrong now.'],"
"'Status':['Status','Whether the hardware was found at all.','not shown - the device is present','Shown means the card or the camera did not answer at startup.'],"
"'Free heap':['Free heap','Free memory overall, external memory included. Useful as a trend, but too coarse to catch the shortage that actually bites - see Free internal DRAM.','stable over days','A steady decline over hours is a leak. A sudden drop is a large allocation that was never released.'],"
"'Min free heap (low-water)':['Min free heap (low-water)','The lowest free memory has ever fallen since boot. Records the worst moment, which a live reading always misses.','comfortably above zero','Close to zero means the box came near an out-of-memory restart even though it looks healthy now.'],"
"'Free internal DRAM':['Free internal DRAM','Free memory of the scarce kind. External memory is plentiful; this pool is not, and encrypted connections compete for it.','above 90 kB','Below about 50 kB, secure connections start failing while everything else still looks fine.'],"
"'Free PSRAM':['Free PSRAM','Free external memory. Camera frames, decode buffers and reply buffers all live here.','megabytes free','Low external memory means large allocations fail - camera frames first.'],"
"'Uptime':['Uptime','Time since the last restart.','hours to days','Repeatedly small means the box is restarting. Read it together with Last reset.'],"
"'Last reset':['Last reset','Why the box last restarted.','power-on, or software after an update','A panic is a crash. If uptime is also small it may be crash-looping, which must be found before anything else is worth investigating.'],"
"'Device time':['Device time','The clock, and where it came from. Dated folders and any comparison against today depend on it.','a correct time from ntp','Not set, or a 1970 date, means no time server was reachable; captures land in an undated folder.'],"
"'SoC temperature':['SoC temperature','Processor temperature. Rises with resolution, streaming and identification; falls sharply when the camera sleeps.','45 to 70 C','Above 75 C is shown red. Sustained high readings shorten the life of the board.'],"
"'WiFi reconnects':['WiFi reconnects','How many times the network connection has been re-established since boot.','low and stable','Climbing means a weak or contested signal. Each reconnect interrupts streaming and uploads.'],"
"'Last reconnect':['Last reconnect','How long ago the network last dropped.','never, or long ago','Recent and repeating points at signal strength or at the access point.'],"
"'HTTP sockets':['HTTP sockets','Connections in use against the maximum. Browsers, the live stream and any integration all consume these.','well under the maximum','At the cap new requests are refused, which looks like the page hanging.'],"
"'iNaturalist':['iNaturalist','Shown only while the identification service has asked us to slow down after too many requests.','not shown at all','While shown, identification is paused. It clears by itself, and it is the only place a rate limit is visible.'],"
"'Chip':['Chip','Processor model and revision.','matches the board you believe you have','A surprise here means a different module than expected.'],"
"'Features':['Features','Radio and security features built into this chip.','-','-'],"
"'PSRAM':['PSRAM','External memory: how it is configured, and how much actually appeared at startup.','the configured mode, megabytes detected','Configured but not detected means the memory did not initialise - usually wiring or a flash-mode mismatch, and the box will be unstable.'],"
"'Flash':['Flash','Storage size, access mode and speed.','the expected size, in QIO mode','A mismatch between the mode and the fitted chip causes boot loops that look like faulty memory.'],"
"'Build':['Build','When this firmware was built, and with which framework version.','matches what you flashed','An older date than expected means the update did not take - often a cached page rather than a failed flash.'],"
"'Network':['Network','The wireless network currently joined.','your preferred network','The secondary network means the preferred one was unreachable.'],"
"'Own MAC':['Own MAC','This box hardware address, for reserving an address on your router.','-','-'],"
"'Size':['Size','Card capacity and free space.','free space for weeks of captures','When full, new captures fail; prune days from the Gallery.'],"
"'Last write':['Last write','Whether the most recent write to the card succeeded.','OK','FAILED means captures are being lost right now. Usually a card that has worked loose or worn out.'],"
"'Auto-recoveries':['Auto-recoveries','How many times the card was silently remounted after an error.','0','Any value means the card is unreliable. Climbing means replace it.'],"
"'Sensor':['Sensor','The camera fitted, detected at startup.','the module you installed','Unknown means it did not answer - check the ribbon cable.'],"
"'Sensor max':['Sensor max','The highest resolution this camera can produce.','-','Higher resolutions slow detection, because the detector shares this one stream.'],"
"'Focus':['Focus','Focus state, on modules with a movable lens. Most modules are fixed-focus and this does nothing.','-','-'],"
"'Resolution':['Resolution','The capture and detection resolution in use.','HD','Higher costs detection speed, because every detect frame must be decoded from it.'],"
"'JPEG quality':['JPEG quality','Compression of saved images. Lower numbers mean better quality and larger files.','-','-'],"
"'Motion triggers':['Motion triggers','Visits detected since boot.','climbing through the day','Flat while birds are present means detection is not firing.'],"
"'Fast-burst gap':['Fast-burst gap','The achieved spacing of the rapid burst taken at the moment of a trigger. The burst exists to catch a bird that stays under a second, so this spacing is the feature.','a few hundred ms','Drifting upward means short visits are being missed, and nothing else would report it.'],"
"'Watchdog recoveries':['Watchdog recoveries','How many times the camera stopped delivering frames and was restarted automatically.','0','Climbing is the early warning of a camera about to fail, visible long before it dies.'],"
"'Model':['Model','Which identification service is active.','the online identifier','Off means visits are saved but never identified.'],"
"'Species set':['Species set','Whether identifications are restricted to species plausible in this region.','restricted to the region','Unrestricted admits geographically impossible matches.'],"
"'Relabel / cloud vocabulary':['Relabel / cloud vocabulary','How many species the correction menu offers.','-','-']"
"};"
"function dInfo(k){var i=DINFO[k];if(!i)return;"
"$g('ipT').innerHTML=i[0];$g('ipD').innerHTML=i[1];"
"$g('ipDefL').innerHTML='Healthy:';$g('ipDef').innerHTML=i[2];"
"$g('ipAltL').innerHTML='If it is wrong:';$g('ipAlt').innerHTML=i[3];"
"$g('ipop').style.display='flex';}"
"function stSensShow(){$g('stSensV').textContent=$g('stSens').value;}"
"var g_cities=" CITIES_JS ";"
"function fillCities(){var s=$g('stLoc');if(!s||s.options.length>1)return;"
"s.innerHTML='<option value=\"\">(no location \\u2013 weaker iNat results)</option>'+"
"g_cities.map(function(c){return '<option value=\"'+c[1]+'\">'+esc(c[0])+'</option>';}).join('');}"
"function stLoad(){fetch('/api/settings').then(r=>r.json()).then(function(c){"
"fillCities();$g('stLoc').value=c.loc||'';"
"(c.mode===1?$g('stFeed'):$g('stNest')).checked=true;"
"$g('stSens').value=c.sens;stSensShow();"
"$g('stCcnt').value=c.ccnt;$g('stCivl').value=c.civl;$g('stCool').value=c.cool;"
"if(c.mount!=null)$g('stMount').value=c.mount;"
"$g('stQtn').value=c.qtn;"
"$g('stConf').value=c.conf;$g('stCap').value=c.cap;$g('stIr').value=c.ir;"
"$g('stLang').value=c.lang;$g('stZoom').checked=c.dzoom==1;"
"$g('stFshut').checked=c.fshut==1;"
"$g('stInatCv').checked=c.inatcv==1;"
"$g('stIkey').value='';"
"$g('stIkey').placeholder=c.ikey_set?'\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep':'(not set)';"
"$g('stIkeyClr').style.display=c.ikey_set?'':'none';"
"$g('stIsess').value='';"
"$g('stIsess').placeholder=c.isess_set?'\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep':'(not set)';"
"$g('stIuser').value=c.iuser||'';"
"$g('stIpass').value='';"
"$g('stIpass').placeholder=c.ipass_set?'\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep':'(not set)';"
"$g('stCloud').value=c.cprov;"
"$g('stCkey').value='';"
"$g('stCkey').placeholder=c.ckey_set?'\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep':'(not set)';"
"$g('stCkeyClr').style.display=c.ckey_set?'':'none';"
"$g('stGkey').value='';"
"$g('stGkey').placeholder=c.gkey_set?'\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep':'(not set)';"
"$g('stGkeyClr').style.display=c.gkey_set?'':'none';"
"$g('stGmodel').value=c.gmodel||'';"
/* System Monitoring (§13). The password follows the same present-only posture
 * as the cloud/iNat secrets: never sent back, blank means "keep stored". */
"$g('stHaEn').checked=c.haen==1;"
"$g('stHaHost').value=c.hahost||'';$g('stHaName').value=c.haname||'';"
"$g('stHaPort').value=c.haport||1883;$g('stHaIv').value=c.haiv||120;"
"$g('stHaUser').value=c.hauser||'';"
"$g('stHaPass').value='';"
"$g('stHaPass').placeholder=c.hapass_set?'\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep':'(not set)';"
"if(c.night!=null)$g('stNight').value=c.night;"
"if(c.nprobe!=null)$g('stNightProbe').value=c.nprobe;"
"$g('stRot').value=q90(c.rot);$g('lvRot').value=q90(c.rot);"
"$g('stMirH').checked=!!c.mirh;$g('stMirV').checked=!!c.mirv;"
"$g('lvMirH').checked=!!c.mirh;$g('lvMirV').checked=!!c.mirv;"
"applyView(q90(c.rot));"
"$g('stRfilt').value=c.rfilt;"
"var rs=$g('stRes');"
"if(![...rs.options].some(o=>o.value==c.res)){var ro=document.createElement('option');"
"ro.value=c.res;ro.textContent='Current ('+c.res+')';rs.appendChild(ro);}"
"$g('stRes').value=c.res;$g('stContrast').value=c.contrast;$g('stAe').value=c.ae_level;g_savedRes=c.res;"
"$g('stSharp').value=c.sharpness;$g('stDen').value=c.denoise;"
"$g('stFocus').value=c.focus_mode;$g('stFocusPos').value=c.focus_pos;"
"stApplyCaps(c);stFocusChange();"
/* The box can run at something other than the saved request — a boot-time
 * degrade (camera_init steps down when a size won't initialize), or a change
 * that hasn't been rebooted into. Say which, instead of showing the request
 * and letting it read as fact (v1.96). */
"var rw=$g('stResWarn');"
"if(c.resActive!=null&&c.resActive>=0&&c.resActive!=c.res){rw.style.display='';"
"rw.textContent='\\u26a0 Running at '+c.resActiveStr+', not the size saved here. "
"Either the change above hasn\\u2019t been rebooted into yet, or that size failed to start at boot "
"(a camera fault survives a soft reboot \\u2014 a power cycle clears it). Reboot to retry; "
"your saved choice is untouched.';}"
"else rw.style.display='none';"
"var q=$g('stQual');"
"if(![...q.options].some(o=>o.value==c.qual)){var op=document.createElement('option');"
"op.value=c.qual;op.textContent='Custom ('+c.qual+')';q.appendChild(op);}"
"q.value=c.qual;"
"var t=$g('stTz');"
"if(![...t.options].some(o=>o.value===c.tz)){var ot=document.createElement('option');"
"ot.value=c.tz;ot.textContent='Custom: '+c.tz;t.appendChild(ot);}"
"t.value=c.tz;"
"var ns=$g('stNtpSel');"
"if([...ns.options].some(o=>o.value===c.ntp&&o.value!=='__custom')){"
"ns.value=c.ntp;$g('stNtpCustom').style.display='none';}else{"
"ns.value='__custom';$g('stNtpCustom').style.display='block';"
"$g('stNtpCustom').value=c.ntp;}"
"});}"
"function ntpSelChange(){var c=$g('stNtpSel').value==='__custom';"
"$g('stNtpCustom').style.display=c?'block':'none';}"
/* System Monitoring (§13). MQTT fails quietly by nature — a wrong password or
 * an unreachable broker just means no entities ever appear in Home Assistant,
 * with nothing on the box to say so. This reports the live client state
 * instead, so a mistake is visible here rather than only in HA. */
"function haStat(){var s=$g('stHaSts');s.textContent='\\u2026 checking';s.style.color='';"
"fetch('/api/ha-status').then(r=>r.json()).then(function(o){"
"if(!o.enabled){s.textContent='Disabled';s.style.color='';return;}"
"if(o.connected){s.textContent='\\u2713 connected \\u2013 '+o.published+' update(s) sent';"
"s.style.color='#3c3';}"
"else{s.textContent='\\u2717 '+(o.error||'connecting\\u2026');s.style.color='#e66';}})"
".catch(function(){s.textContent='\\u2717 check failed';s.style.color='#e66';});}"
/* Night Sleep (§14). Reports the live state rather than only the setting: a
 * sleeping box looks identical to a broken one from the outside, which is the
 * whole reason the luma reading is surfaced here. */
"function nightFmt(o){"
"if(o.mode==0)return'Disabled \\u2013 always online';"
"var t=(o.state=='sleeping')?('\\ud83c\\udf19 Asleep'+(o.asleepS>60?' for '+Math.round(o.asleepS/60)+' min':'')):"
"((o.state=='probing')?'\\u2026 checking the light':'\\u2600\\ufe0f Online');"
"if(o.luma>=0)t+=' \\u2013 last reading '+o.luma+'/255';"
"if(o.dark&&o.hold)t+=' \\u2013 dark, but held by: '+o.hold;"
"if(o.mode==2&&o.state=='sleeping')t+=' (deep sleep between checks)';"
"return t;}"
"function nightStat(){var s=$g('stNightSts');s.textContent='\\u2026';s.style.color='';"
"fetch('/api/night').then(r=>r.json()).then(function(o){s.textContent=nightFmt(o);})"
".catch(function(){s.textContent='\\u2717 status failed';s.style.color='#e66';});}"
"function nightWake(){var s=$g('stNightSts');s.textContent='\\u2026 waking';s.style.color='';"
"fetch('/api/night',{method:'POST'}).then(r=>r.json()).then(function(o){"
"s.textContent=nightFmt(o);})"
".catch(function(){s.textContent='\\u2717 wake failed';s.style.color='#e66';});}"
/* One firmware runs every supported sensor, so the Settings tab has to match
 * itself to whatever camera this particular box has. The server reports the
 * detected capabilities in /api/settings (cam*); everything the fitted sensor
 * can't do is REMOVED rather than disabled, so nobody saves a setting that
 * silently does nothing. */
"function stApplyCaps(c){"
"var mx=(c.camMaxRes==null?7:c.camMaxRes);"
"var rs=$g('stRes');"
"[...rs.options].forEach(function(o){"
"if(o.value>mx&&o.value!=c.res)o.remove();});"
"var cap=$g('stCamCaps');"
"if(c.camName){var ex=[];if(c.camSharp)ex.push('sharpness');if(c.camDenoise)ex.push('denoise');"
"if(c.camAF)ex.push('autofocus');"
"cap.textContent='Detected camera: '+c.camName+' \\u2014 up to '+(c.camMaxResStr||'?')"
"+(ex.length?', with '+ex.join(', '):'');}"
"else cap.textContent='';"
/* Sharpness/denoise exist on OV5640-class sensors only; the OV2640's driver
 * setters are stubs that return an error for every value. */
"var sh=c.camSharp?'':'none';"
"$g('stSharp').style.display=sh;$g('stSharpL').style.display=sh;"
"var dn=c.camDenoise?'':'none';"
"$g('stDen').style.display=dn;$g('stDenL').style.display=dn;"
/* Autofocus stays visible whenever the build supports it, because it can only
 * be detected AFTER the operator turns it on (the AF firmware download is what
 * proves it) — hiding it would make it unreachable. */
"var af=c.camAFBuild?'':'none';"
"$g('stFocus').style.display=af;$g('stFocusL').style.display=af;"
"}"
"function stFocusChange(){"
"var m=$g('stFocus').value;"
"$g('stFocusManual').style.display=(m=='2')?'':'none';"
"$g('stFocusNow').style.display=(m=='0')?'none':'inline-block';"
"}"
"function focusNow(){var s=$g('stFocusSts');s.textContent='Focusing\\u2026';"
"fetch('/api/focus',{method:'POST'}).then(r=>r.text()).then(function(t){"
"s.textContent=t;setTimeout(function(){s.textContent='';},6000);})"
".catch(function(){s.textContent='failed';});}"
"var fa={x:300,y:300,w:400,h:400,peak:0,url:null,busy:false,drag:null,timer:null,locked:false};"
"function faPt(e){var r=$g('faLive').getBoundingClientRect();return [Math.min(1,Math.max(0,(e.clientX-r.left)/r.width)),Math.min(1,Math.max(0,(e.clientY-r.top)/r.height))];}"
"function faDrawBox(){var b=$g('faBox');b.style.left=(fa.x/10)+'%';b.style.top=(fa.y/10)+'%';b.style.width=(fa.w/10)+'%';b.style.height=(fa.h/10)+'%';}"
"function faSet(a,b){var x0=Math.min(a[0],b[0]),y0=Math.min(a[1],b[1]),x1=Math.max(a[0],b[0]),y1=Math.max(a[1],b[1]);fa.x=Math.round(x0*1000);fa.y=Math.round(y0*1000);fa.w=Math.max(40,Math.round((x1-x0)*1000));fa.h=Math.max(40,Math.round((y1-y0)*1000));faDrawBox();}"
"function faDown(e){fa.drag=faPt(e);e.currentTarget.setPointerCapture(e.pointerId);e.preventDefault();}"
"function faMove(e){if(fa.drag)faSet(fa.drag,faPt(e));}"
"function faUp(e){if(!fa.drag)return;faSet(fa.drag,faPt(e));fa.drag=null;faTick();}"
"function faTick(){clearTimeout(fa.timer);var p=$g('faBlock');if(!p||!p.offsetParent){if(fa.locked){fa.locked=false;fetch('/api/focus-lock?on=0',{method:'POST'}).catch(function(){});}fa.timer=setTimeout(faTick,2000);return;}if(fa.busy){fa.timer=setTimeout(faTick,300);return;}fa.busy=true;"
"if(!fa.locked){fa.locked=true;fetch('/api/focus-lock?on=1',{method:'POST'}).catch(function(){});}"
"fetch('/api/focus-crop?x='+fa.x+'&y='+fa.y+'&w='+fa.w+'&h='+fa.h+'&_='+Date.now(),{cache:'no-store'})"
".then(function(r){if(!r.ok)throw new Error('HTTP '+r.status);var s=r.headers.get('X-Focus-Score');return r.blob().then(function(b){return {b:b,s:s};});})"
".then(function(o){var old=fa.url;fa.url=URL.createObjectURL(o.b);$g('faCrop').src=fa.url;if(old)URL.revokeObjectURL(old);var sc=parseInt(o.s,10)||0;if(sc>fa.peak)fa.peak=sc;$g('faScore').textContent='Sharpness '+sc+' - peak '+fa.peak;})"
".catch(function(e){$g('faScore').textContent='No frame: '+e.message;})"
".then(function(){fa.busy=false;fa.timer=setTimeout(faTick,1200);});}"
"function faReset(){fa.peak=0;$g('faScore').textContent='';}"
"function faSnap(){$g('faLive').src='/api/focus-crop?x=0&y=0&w=1000&h=1000&_='+Date.now();}"
"setTimeout(faTick,1500);"
"function stSave(){"
"var ntp=$g('stNtpSel').value==='__custom'?$g('stNtpCustom').value:$g('stNtpSel').value;"
"var b='mode='+($g('stFeed').checked?'feeder':'nestbox')"
"+'&sens='+$g('stSens').value+'&ccnt='+$g('stCcnt').value"
"+'&civl='+$g('stCivl').value+'&cool='+$g('stCool').value"
"+'&mount='+$g('stMount').value"
"+'&qtn='+$g('stQtn').value"
"+'&conf='+$g('stConf').value+'&cap='+$g('stCap').value"
"+'&rfilt='+$g('stRfilt').value"
"+'&qual='+$g('stQual').value+'&ir='+$g('stIr').value"
"+'&rot='+$g('stRot').value+'&res='+$g('stRes').value"
"+'&mirh='+($g('stMirH').checked?1:0)+'&mirv='+($g('stMirV').checked?1:0)"
"+'&contrast='+$g('stContrast').value+'&ael='+$g('stAe').value"
"+'&sharp='+$g('stSharp').value+'&dn='+$g('stDen').value"
"+'&fmode='+$g('stFocus').value+'&fpos='+$g('stFocusPos').value"
"+'&tz='+encodeURIComponent($g('stTz').value)"
"+'&ntp='+encodeURIComponent(ntp)"
"+'&lang='+$g('stLang').value"
"+'&dzoom='+($g('stZoom').checked?1:0)"
"+'&fshut='+($g('stFshut').checked?1:0)"
"+'&inatcv='+($g('stInatCv').checked?1:0)"
"+'&loc='+encodeURIComponent($g('stLoc').value)"
"+($g('stIkey').value?'&ikey='+encodeURIComponent($g('stIkey').value):'')"
"+'&iuser='+encodeURIComponent($g('stIuser').value)"
"+($g('stIpass').value?'&ipass='+encodeURIComponent($g('stIpass').value):'')"
"+'&cprov='+$g('stCloud').value"
"+'&gmdl='+encodeURIComponent($g('stGmodel').value.trim())"
"+'&haen='+($g('stHaEn').checked?1:0)"
"+'&hahost='+encodeURIComponent($g('stHaHost').value.trim())"
"+'&haname='+encodeURIComponent($g('stHaName').value.trim())"
"+'&haport='+$g('stHaPort').value+'&haiv='+$g('stHaIv').value"
"+'&hauser='+encodeURIComponent($g('stHaUser').value)"
"+($g('stHaPass').value?'&hapass='+encodeURIComponent($g('stHaPass').value):'')"
"+'&night='+$g('stNight').value"
"+'&nprobe='+$g('stNightProbe').value"
/* An empty key field means "keep the stored key" — the handler treats an
 * absent ckey/gkey as unchanged, so never send an empty one. gmdl is always
 * sent (present-only on the server): blank resets it to the default. */
"+($g('stCkey').value?'&ckey='+encodeURIComponent($g('stCkey').value):'')"
"+($g('stGkey').value?'&gkey='+encodeURIComponent($g('stGkey').value):'');"
"fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})"
".then(r=>r.json()).then(function(o){"
"$g('stSts').textContent=o.ok?'Saved & applied \\u2713':'Save failed';"
"if(o.ok&&$g('stCkey').value){$g('stCkey').value='';"
"$g('stCkey').placeholder='\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep';}"
"if(o.ok&&$g('stGkey').value){$g('stGkey').value='';"
"$g('stGkey').placeholder='\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep';}"
"if(o.ok&&$g('stIkey').value){$g('stIkey').value='';"
"$g('stIkey').placeholder='\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep';}"
"$g('lvRot').value=$g('stRot').value;"
"$g('lvMirH').checked=$g('stMirH').checked;$g('lvMirV').checked=$g('stMirV').checked;"
"applyView($g('stRot').value);"
"if(o.ok&&$g('stRes').value!==String(g_savedRes)){g_savedRes=+$g('stRes').value;"
"if(confirm('Resolution change needs a reboot to take effect. Reboot now?'))"
"fetch('/api/reboot',{method:'POST'}).then(()=>alert('Rebooting\\u2026'));}"
"setTimeout(function(){$g('stSts').textContent='';},4000);})"
".catch(function(){$g('stSts').textContent='Save failed';});}"
/* p: 1=Claude, 2=Gemini. Save any typed key first, so "paste key, press Test"
 * does what it looks like it does rather than testing the previous key. */
"function cldTest(p){var kf=p==2?'stGkey':'stCkey',sf=p==2?'stGemSts':'stCldSts',kn=p==2?'gkey':'ckey';"
"var s=$g(sf);s.textContent='\\u2026 testing';"
"var pre=$g(kf).value?fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:kn+'='+encodeURIComponent($g(kf).value)}).then(function(){stLoad();}):Promise.resolve();"
"pre.then(function(){return fetch('/api/cloud-test?p='+p);}).then(r=>r.json()).then(function(o){"
"s.textContent=(o.ok?'\\u2713 ':'\\u2717 ')+o.msg;s.style.color=o.ok?'#3c3':'#e66';})"
".catch(function(){s.textContent='\\u2717 test failed';s.style.color='#e66';});}"
/* An empty key box means "keep the stored key", so deleting one needs its own
 * action — otherwise a billable secret could never be removed from the device. */
"function ckeyClear(p){var nm=p==2?'Gemini':'Claude',cf=p==2?'gkeyclear':'ckeyclear';"
"if(!confirm('Forget the stored '+nm+' API key? If it is the active provider, "
"cloud identification stops until you paste a new one.'))return;"
"fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:cf+'=1'})"
".then(r=>r.json()).then(function(o){$g('stSts').textContent=o.ok?'Key forgotten \\u2713':'Failed';"
"stLoad();setTimeout(function(){$g('stSts').textContent='';},4000);})"
".catch(function(){$g('stSts').textContent='Failed';});}"
/* iNaturalist: save any typed token first, then validate it against /users/me. */
"function inatTest(){var s=$g('stInatSts');s.textContent='\\u2026 testing';"
"var pre=$g('stIkey').value?fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'ikey='+encodeURIComponent($g('stIkey').value)}).then(function(){stLoad();}):Promise.resolve();"
"pre.then(function(){return fetch('/api/inat-test');}).then(r=>r.json()).then(function(o){"
"s.textContent=(o.ok?'\\u2713 ':'\\u2717 ')+o.msg;s.style.color=o.ok?'#3c3':'#e66';})"
".catch(function(){s.textContent='\\u2717 test failed';s.style.color='#e66';});}"
/* Save any typed session cookie first, then mint a fresh JWT from it. */
"function inatRefresh(){var s=$g('stInatSts');s.textContent='\\u2026 refreshing token';"
"var pre=$g('stIsess').value?fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'isess='+encodeURIComponent($g('stIsess').value)}).then(function(){"
"$g('stIsess').value='';$g('stIsess').placeholder='\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep';}):Promise.resolve();"
"pre.then(function(){return fetch('/api/inat-refresh',{method:'POST'});}).then(r=>r.json()).then(function(o){"
"s.textContent=(o.ok?'\\u2713 ':'\\u2717 ')+o.msg;s.style.color=o.ok?'#3c3':'#e66';stLoad();})"
".catch(function(){s.textContent='\\u2717 refresh failed';s.style.color='#e66';});}"
/* Save any typed username/password first, then log in and mint a JWT (v2.43). */
"function inatLogin(){var s=$g('stInatSts');s.textContent='\\u2026 logging in';"
"var b=[];if($g('stIuser').value)b.push('iuser='+encodeURIComponent($g('stIuser').value));"
"if($g('stIpass').value)b.push('ipass='+encodeURIComponent($g('stIpass').value));"
"var pre=b.length?fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b.join('&')}).then(function(){"
"$g('stIpass').value='';$g('stIpass').placeholder='\\u2022\\u2022\\u2022\\u2022\\u2022 saved \\u2013 leave blank to keep';}):Promise.resolve();"
"pre.then(function(){return fetch('/api/inat-login',{method:'POST'});}).then(r=>r.json()).then(function(o){"
"s.textContent=(o.ok?'\\u2713 ':'\\u2717 ')+o.msg;s.style.color=o.ok?'#3c3':'#e66';stLoad();})"
".catch(function(){s.textContent='\\u2717 login failed';s.style.color='#e66';});}"
"function ikeyClear(){if(!confirm('Forget the stored iNaturalist token? iNat primary "
"identification stops until you paste a new one.'))return;"
"fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'ikeyclear=1'})"
".then(r=>r.json()).then(function(o){$g('stSts').textContent=o.ok?'Token forgotten \\u2713':'Failed';"
"stLoad();setTimeout(function(){$g('stSts').textContent='';},4000);})"
".catch(function(){$g('stSts').textContent='Failed';});}"
"function cfgExport(){window.location='/api/settings/export';}"
"function cfgPick(){$g('cfgFile').click();}"
"function cfgImport(inp){var f=inp.files[0];if(!f){return;}var rd=new FileReader();"
"rd.onload=function(){fetch('/api/settings',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},body:rd.result})"
".then(r=>r.json()).then(function(o){"
"$g('cfgSts').textContent=o.ok?'Restored \\u2713':'Restore failed';"
"if(o.ok){stLoad();}"
"setTimeout(function(){$g('cfgSts').textContent='';},5000);})"
".catch(function(){$g('cfgSts').textContent='Restore failed';});};"
"rd.readAsText(f);inp.value='';}"
/* Every Debug row documents itself: when DINFO knows this label the row gets
 * the same (i) affordance the Settings tab uses. Keyed by the LABEL, so a new
 * row needs no second edit at the call site - add a DINFO entry and it
 * appears (v3.33). */
"function drow(k,v,cls){"
"var i=DINFO[k]?' <span class=inf onclick=\"dInfo(\\''+k+'\\')\">i</span>':'';"
"return '<div class=drow><span>'+k+i+'</span>"
"<span'+(cls?' class='+cls:'')+'>'+v+'</span></div>';}"
"function fmtAge(s){if(s<0)return 'never';"
"var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);"
"return d?d+'d '+h+'h':h?h+'h '+m+'m':m?m+'m '+(s%60)+'s':s+'s';}"
"function loadDebug(){Promise.all([fetch('/api/sysinfo').then(r=>r.json()),"
"fetch('/api/motion').then(r=>r.json()).catch(()=>null),"
"fetch('/api/status').then(r=>r.json()).catch(()=>null)])"
".then(function(a){var d=a[0],m=a[1],s=a[2];"
"$g('dSys').innerHTML="
"drow('Free heap',Math.round(d.heap/1024)+' KB')+"
"drow('Min free heap (low-water)',Math.round(d.heapMin/1024)+' KB, '+fmtAge(d.heapMinAgo)+' ago')+"
"drow('Frame grab, slowest since boot / today',d.grabMax+' / '+d.grabMaxDay+' ms')+"
"drow('Frame decode, slowest since boot / today',d.decodeMax+' / '+d.decodeMaxDay+' ms')+"
"drow('Detect cadence, slowest since boot / today',d.loopMax+' / '+d.loopMaxDay+' ms')+"
"drow('Capture time, slowest since boot / today',d.captureMax+' / '+d.captureMaxDay+' ms')+"
"drow('Classifier hand-off, slowest since boot / today',d.submitMax+' / '+d.submitMaxDay+' ms')+"
"drow('Classification queue peak, since boot / today',d.clsQPeak+' / '+d.clsQPeakDay)+"
"drow('Free heap low-water, today',Math.round(d.heapMinDay/1024)+' KB')+"
"drow('Today: WiFi reconnects / capture events / motion triggers',d.wifiRecDay+' / '+d.eventsDay+' / '+d.triggersDay)+"
"drow('Today: camera recoveries / oversized rejections / classification drops',d.camRecDay+' / '+d.rejectedDay+' / '+d.clsDropsDay)+"
"drow('Bird visits: today / all time',d.visitsToday+' / '+d.visitsTotal)+"
"(d.heapInt!=null?drow('Free internal DRAM',Math.round(d.heapInt/1024)+' KB (largest block '+Math.round(d.heapIntBig/1024)+' KB)',d.heapInt<40960?'bad':(d.heapInt<81920?'':'ok'))+"
"drow('Free PSRAM',Math.round(d.heapPsram/1024)+' KB (largest block '+Math.round(d.heapPsramBig/1024)+' KB)'):'')+"
"drow('Uptime',fmtAge(d.uptime))+"
"drow('Last reset',d.resetReason,(d.resetReason==='power-on'||d.resetReason==='software')?'':'bad')+"
"drow('Device time',(d.time?d.time+' ('+d.clockSrc+')':'not set'),(d.time?(d.clockSrc==='ntp'?'ok':''):'bad'))+"
"drow('SoC temperature',(d.socTempC>-100?d.socTempC.toFixed(1)+'\\u00b0C':'n/a'),(d.socTempC>75?'bad':(d.socTempC>-100?'ok':'')))+"
"drow('WiFi reconnects',d.wifiDisc)+"
"drow('Last reconnect',fmtAge(d.wifiDiscAgo)+(d.wifiDiscAgo<0?'':' ago'))+"
"drow('HTTP sockets',(d.httpdSock==null||d.httpdSock<0?'n/a':d.httpdSock+' / '+d.httpdSockMax),"
"(d.httpdSock>=0&&d.httpdSockMax&&d.httpdSock>=d.httpdSockMax-1)?'bad':'')"
"+drow('Detector',(m==null?'n/a':(m.frames+' frames, '+m.loopMs+' ms/frame'+(m.decErr?', '+m.decErr+' decode errors':''))),"
"(m&&m.decErr>0)?'bad':'')"
"+drow('Last frame',(m==null?'n/a':(m.liveClust+'% cluster ('+m.liveCells+' cells) vs '+m.thr+'% needed, zone '+m.livePct+'%'+(m.gstep?', light step':''))),'')"
"+drow('Classification time',(d.lastInferenceMs==null||d.lastInferenceMs<0?'no event yet':(d.lastInferenceMs+' ms'+(d.clsUploads?' over '+d.clsUploads+' frame(s)'+(d.clsCalls&&d.clsCalls>d.clsUploads?', '+d.clsCalls+' calls':'')+(s&&s.lastFrames?' of '+s.lastFrames+' saved':''):''))),'')"
"+drow('iNaturalist response',(d.inatMs==null||d.inatMs<0?'no call yet':(d.inatMs+' ms')),(d.inatMs>10000)?'bad':'')"
"+drow('Frame read from card',(d.sdReadMs==null?'n/a':(d.sdReadMs+' ms, worst '+d.sdReadMax+' ms')),(d.sdReadMax>1500)?'bad':'')"
"+drow('Capture time',(m==null?'n/a':(m.capMs+' ms, worst '+m.capMax+' ms')),(m&&m.capMax>10000)?'bad':'')"
"+drow('Classifier handoff',(m==null?'n/a':(m.subMs+' ms, worst '+m.subMax+' ms')),(m&&m.subMax>0)?'bad':'')"
"+drow('Classification queue',(d.clsQ==null?'n/a':d.clsQ+' / '+d.clsQMax+' (peak '+d.clsQPeak+')'),"
"(d.clsQ!=null&&d.clsQMax&&d.clsQ>=d.clsQMax-4)?'bad':'')"
"+((d.clsQDrops>0)?drow('Queue drops',d.clsQDrops+' event(s) lost to a full queue','bad'):'')"
"+((d.inatCooldown>0)?drow('iNaturalist','rate-limited \\u2014 cooling down '+d.inatCooldown+'s','bad'):'');"
/* Hardware card (v2.76): board identity, so a suspect module can be compared
 * against the reference unit over HTTP instead of a serial cable. The PSRAM row
 * is the load-bearing one — configured mode/clock vs MB actually detected, red
 * when a mode is configured but nothing came up. */
"$g('dHw').innerHTML="
"drow('Chip',(d.chipModel||'?')+' rev '+(d.chipRev||'?')+', '+(d.chipCores||0)"
"+' cores @ '+(d.cpuMhz||0)+' MHz')+"
"drow('Features',d.chipFeat||'\\u2014')+"
"drow('PSRAM',(d.psramMode==='disabled')?'disabled in this build':"
"((d.psramMode||'?')+' @ '+(d.psramSpeedMhz||0)+' MHz \\u2014 '+(d.psramMB||0)+' MB detected'),"
"(d.psramMode==='disabled')?'':((d.psramMB>0)?'ok':'bad'))+"
/* No embedded-PSRAM row on purpose (v2.77). CHIP_FEATURE_EMB_PSRAM reads
 * false on this reference unit AND on a bench board whose esptool output says
 * "Embedded PSRAM 8MB (AP_3v3)", so the runtime bit does not agree with
 * esptool and cannot identify a module. chipEmbPsram stays in the JSON for
 * completeness, but showing it here only invites a false comparison. Use the
 * camera sensor PID (Camera card) and flashId for board identity instead. */
"drow('Flash',(d.flashMB||0)+' MB, '+(d.flashMode||'?')+' @ '+(d.flashFreq||'?')"
"+' (id '+(d.flashId||'?')+')')+"
"drow('Build',(d.buildDate||'?')+' \\u2014 IDF '+(d.idfVer||'?'));"
"$g('dWifi').innerHTML="
"drow('Network',d.apSsid||'\\u2014')+"
"drow('RSSI',d.rssi+' dBm')+drow('Channel',d.ch)+drow('Own MAC',d.mac);"
"$g('dSd').innerHTML=d.sdPresent?"
"drow('Card',d.sdCard)+drow('Size',d.sdTotalMB+' MB total, '+d.sdFreeMB+' MB free')+"
"drow('Last write',d.sdWriteOk?'OK':'FAILED',d.sdWriteOk?'ok':'bad')+"
"drow('Auto-recoveries',(d.sdRemounts||0)+(d.sdRemounts?' \\u2014 card may be wearing':''),(d.sdRemounts?'':'ok')):"
"drow('Status','no SD card','bad');"
"$g('dCam').innerHTML=d.camPresent?"
"drow('Sensor',(d.camName||'?')+' (PID 0x'+d.camPid.toString(16)+')')+"
/* What this particular sensor can do, so a board swap is visible here rather
 * than only as a differently-populated Settings tab (v2.81). */
"drow('Sensor max',(d.camMaxResStr||'\\u2014')+"
"((d.camSharp||d.camDenoise||d.camAF)?' \\u2014 '+[d.camSharp?'sharpness':'',"
"d.camDenoise?'denoise':'',d.camAF?'autofocus':''].filter(Boolean).join(', '):''))+"
"drow('Focus',d.camAF?(d.camFocusLocked?'locked':'not locked')"
":('unavailable \\u2014 '+(d.camAFErr||'?')))+"
"drow('Resolution',d.camRes)+"
"drow('JPEG quality',d.camQuality)+"
"drow('Motion triggers',(d.motionTriggers||0))+"
/* Fast-burst speed (v2.60): the true measured average gap between the 4 fast
 * frames — last event + a 4-event moving average. Always shown (with a waiting
 * placeholder before the first event) so it's clearly there. */
"drow('Fast-burst gap',d.fastAvgMs?((d.fastLastMs||0)+' ms (avg '+(d.fastAvgMs||0)+' ms)'):'\\u2014 waiting for an event')+"
"drow('Watchdog recoveries',(d.camRecoveries||0)+(d.camRecoveryAgo>=0?' (last '+fmtAge(d.camRecoveryAgo)+' ago)':''),(d.camRecoveries?'':'ok'))+"
"(d.camFault?drow('Camera fault','YES \\u2014 needs a manual power cycle','bad'):'')"
/* A non-zero self-clear count means the fault flag had gone STALE — the camera
 * was declared dead and then delivered frames anyway (v2.97). Worth showing
 * even though it is the good outcome: it is the only trace that the box spent
 * time reporting a camera fault it did not have. */
"+((d.camFaultClears||0)?drow('Camera fault self-cleared',d.camFaultClears+'\\u00d7 (a real frame disproved the fault)','ok'):'')"
":(window.g_asleep?drow('Status','asleep for the night (powered down)','ok'):drow('Status','no camera','bad'));"
/* Species ID card, reworked for the iNat-only world (v2.71): the region row
 * shows the REAL Norway allowlist (species_in_region, 147 entries), the vocab
 * row is honest about what the 31 is, and Last classification is the timed
 * tier cascade of the most recent event (was a dead on-device counter). */
"$g('dCls').innerHTML="
"drow('Model',d.clsModel||'off \\u2014 enable iNaturalist in Settings',d.clsModel?'':'bad')+"
"drow('Species set',d.clsRfilt?('Norway only \\u2014 '+(d.clsRegion||0)+' species allowlist')"
":'All species (no region filter)')+"
"drow('Relabel / cloud vocabulary',d.clsLabels+' species')+"
"drow('Last classification',d.lastInferenceMs<0?'none since boot'"
":((d.lastInferenceMs/1000).toFixed(1)+' s (all tiers, incl. network)'));"
"}).catch(()=>{});}"
"function dbgGpio(lvl){var n=$g('dbgGpioNum').value;"
"fetch('/api/debug/gpio',{method:'POST',"
"headers:{'Content-Type':'application/x-www-form-urlencoded'},"
"body:'num='+n+'&level='+lvl}).then(function(r){"
"return r.text().then(function(t){return {ok:r.ok,t:t};});"
"}).then(function(o){"
"$g('dbgGpioSts').textContent=o.ok?('GPIO'+n+' = '+lvl):o.t;"
"}).catch(function(){$g('dbgGpioSts').textContent='request failed';});}"
"function otaUpload(){"
"var f=$g('otaFile').files[0];var p=$g('otaProg');"
"if(!f){p.textContent='Select a .bin file first';return;}"
"var xhr=new XMLHttpRequest();"
"xhr.open('POST','/ota/upload',true);"
"xhr.setRequestHeader('Content-Type','application/octet-stream');"
"xhr.upload.onprogress=function(e){"
"if(e.lengthComputable)p.textContent='Uploading: '+Math.round(e.loaded/e.total*100)+'%';};"
"xhr.onload=function(){p.textContent=xhr.status===200?"
"'Success \\u2014 rebooting\\u2026':'Error: '+xhr.responseText;};"
"xhr.onerror=function(){p.textContent='Upload error';};"
"xhr.send(f);}"
"var g_fwver='" FIRMWARE_VERSION "';"
/* Daily update check (v3.43): the device asks GitHub once a day and reports
 * latest/updAvail/updAgeS/updErr on /api/status; the header note links here. */
"function goOta(){show('otap',$g('tabOta'));window.scrollTo(0,0);return false;}"
"function updT(t){return (g_i18n&&g_i18n[t])||t;}"
"function updAgo(x){return x<3600?Math.max(1,Math.round(x/60))+' min':Math.round(x/3600)+' h';}"
"function updShow(s){var a=!!(s.updAvail&&s.latest),n=$g('updN'),u=$g('updSts');"
"if(n){n.style.display=a?'':'none';if(a)n.textContent='('+updT('update available')+' v'+s.latest+')';}"
"if(!u||s.latest==null)return;"
"var t=updT('Latest release on GitHub')+': '+(s.latest?'v'+s.latest:'—');"
"if(s.latest)t+=a?' — '+updT('update available'):' — '+updT('up to date');"
"if(s.updAgeS>=0)t+=' ('+updT('checked')+' '+updAgo(s.updAgeS)+')';"
"if(s.updErr)t+=' — '+updT('last check failed')+': '+s.updErr;"
"u.textContent=t;}"
/* List this repo's releases via the GitHub API (CORS-open); the device can't
 * fetch the asset itself for listing, but the browser can read the JSON. */
"function ghLoad(){var s=$g('ghRel');s.innerHTML='<option>Loading\\u2026</option>';$g('ghSts').textContent='';"
"fetch('https://api.github.com/repos/SEspe/BirdBox/releases?per_page=100')"
".then(function(r){if(!r.ok)throw 0;return r.json();}).then(function(a){s.innerHTML='';var nn=0;"
"a.forEach(function(rel){var as=(rel.assets||[]).find(function(x){return /\\.bin$/i.test(x.name);});if(!as)return;"
"var o=document.createElement('option');o.value=as.browser_download_url;"
"var cur=(rel.tag_name===('v'+g_fwver)||rel.tag_name===g_fwver);"
"o.textContent=rel.tag_name+(cur?' (running)':'')+' \\u2013 '+Math.round(as.size/1024)+' KB';"
"s.appendChild(o);nn++;});"
"if(!nn)s.innerHTML='<option>no releases with a .bin asset</option>';})"
".catch(function(){s.innerHTML='<option>couldn\\u2019t reach GitHub</option>';"
"$g('ghSts').textContent='GitHub API unreachable (device/PC offline, or rate-limited \\u2014 60 req/h unauthenticated). Try again later, or use manual upload above.';});}"
"function ghFlash(){var s=$g('ghRel');var url=s.value;"
"if(!url||url.indexOf('https://')!==0){alert('Load and pick a release first');return;}"
"var lbl=s.options[s.selectedIndex].textContent;"
"if(!confirm('Download and flash '+lbl+'?\\nThe device reboots into it; rollback protects against a bad image.'))return;"
"$g('ghProg').style.display='';$g('ghFill').style.width='0%';$g('ghTxt').textContent='connecting\\u2026';$g('ghSts').textContent='';"
"fetch('/ota/from-url',{method:'POST',headers:{'Content-Type':'text/plain'},body:url})"
".then(function(r){return r.json();}).then(function(o){if(!o.ok){$g('ghTxt').textContent=o.error||'failed to start';return;}ghPoll();})"
".catch(function(){$g('ghTxt').textContent='could not start update';});}"
"function ghPoll(){fetch('/ota/from-url').then(function(r){return r.json();}).then(function(o){"
"if(o.state==='running'){var pct=o.total>0?Math.round(o.read*100/o.total):0;"
"$g('ghFill').style.width=pct+'%';$g('ghTxt').textContent='downloading '+Math.round(o.read/1024)+' KB'+(o.total>0?(' / '+Math.round(o.total/1024)+' KB ('+pct+'%)'):'');"
"setTimeout(ghPoll,1000);}"
"else if(o.state==='done'){$g('ghFill').style.width='100%';$g('ghTxt').textContent=o.msg||'done \\u2014 rebooting';"
"$g('ghSts').textContent='Flashed \\u2014 the device is rebooting into the new version. Refresh this page in ~20 s.';}"
"else if(o.state==='failed'){$g('ghTxt').textContent='failed';"
"$g('ghSts').textContent='Update failed \\u2014 the device kept the current version. '+(o.msg||'');}"
"else setTimeout(ghPoll,1000);"
"}).catch(function(){setTimeout(ghPoll,2000);});}"
"</script></body></html>";

/* ── MJPEG live stream (FSD §3.3) ───────────────────────────────────────────
 * multipart/x-mixed-replace, one JPEG per part. ESP-IDF's httpd is single-
 * threaded, so an endless synchronous handler would block every other
 * request; each stream client instead runs in its own task on an async
 * request copy (httpd_req_async_handler_begin), keeping the UI responsive.
 * Max 2 concurrent clients (memory bound, §3.3) — further clients get 503. */
#define STREAM_MAX_CLIENTS  2
#define STREAM_BOUNDARY     "\r\n--frame\r\n"
#define STREAM_PART_HDR     "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n"

static volatile int s_stream_clients = 0;

/* HTTP server socket pool. Raised from esp_http_server's default 7 to give
 * headroom: with a small pool, a long-lived browser UI (keep-alive polls + the
 * jerky HD stream reconnecting) can leave most slots in slow-to-reclaim states,
 * so a fresh request after idle stalls ~recv_wait_timeout seconds while an old
 * socket is purged — the "reboot cures sluggishness" root cause (FSD v2.13).
 * Needs CONFIG_LWIP_MAX_SOCKETS >= this + 3 (set to 16 in sdkconfig.defaults).
 * s_httpd is the running handle, exposed here so h_sysinfo can report the live
 * socket count (httpd_get_client_list) to confirm the pool never saturates. */
#define HTTPD_MAX_SOCKETS   12
static httpd_handle_t s_httpd = NULL;

/* Has the stream client closed its TCP connection? A browser that navigates
 * away, clears the <img> src, or reloads sends a FIN, but the MJPEG client
 * never sends request data — so any readability on the socket means EOF (recv
 * 0) or error, i.e. the client is gone. Polling this each frame frees the slot
 * promptly; without it the task only noticed on a *send* failure, which a
 * half-open socket can defer indefinitely, leaking the slot until reboot (the
 * "stream busy / no video after a while" bug). */
static bool stream_peer_closed(int fd)
{
    if (fd < 0) return false;
    char b;
    int r = recv(fd, &b, 1, MSG_DONTWAIT | MSG_PEEK);
    if (r == 0) return true;                       /* orderly close (FIN) */
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return true;  /* RST/error */
    return false;                                   /* r>0 (unexpected data) or EAGAIN: still open */
}

/* Per-stream arguments: the request and its frame-rate cap (v3.88). fps 0 means
 * full rate, which is what every stream did before. */
typedef struct { httpd_req_t *req; int fps; } stream_arg_t;

/* Stream cap (v3.89): while the chip is WARM, or two streams are open, a stream
 * runs at most this many frames per second, whatever rate the viewer chose. Full rate, 5 fps and 2 fps
 * were measured at 2 streams: +11, +9 and +4 °C over the same five minutes. */
#define STREAM_CAP_FPS 2

/* Debug (v3.89): the frame rate the newest stream thread is pacing at, from its
 * warm check; -1 until a stream has run. Shown as streamFpsEff on /api/status. */
static volatile int s_stream_fps_eff = -1;

static void stream_task(void *arg)
{
    stream_arg_t *sa = (stream_arg_t *) arg;
    httpd_req_t *req = sa->req;
    int req_fps = sa->fps;
    int64_t interval_us = req_fps > 0 ? 1000000 / req_fps : 0;
    free(sa);
    httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=frame");
    int fd = httpd_req_to_sockfd(req);

    /* Bound the ungraceful-disconnect case: if a client vanishes *without*
     * closing (Wi-Fi drop, sleep, power off) it sends no FIN, so the peer-close
     * poll below never sees it; instead its unacked frames fill the TCP send
     * buffer and the next send blocks. SO_SNDTIMEO makes that blocked send fail
     * after 5 s instead of hanging (and holding the slot) until the stack's much
     * longer retransmit timeout. A live client ACKs in milliseconds, so this
     * only ever trips a genuinely dead one. */
    if (fd >= 0) {
        struct timeval snd_to = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));
    }

    char hdr[64];
    int64_t next_therm_us = 0;
    for (;;) {
        if (stream_peer_closed(fd)) break;         /* client gone — free the slot now */
        int64_t frame_t0 = esp_timer_get_time();
        if (esp_timer_get_time() >= next_therm_us) {       /* chip-hot stop (v3.85) */
            next_therm_us = esp_timer_get_time() + 2000000;
            float sc = 0;
            therm_level_t lvl = therm_sample(&sc);
            if (lvl == THERM_HOT) {
                ESP_LOGW(TAG, "stream stopped: chip at %.1f C", sc);
                break;
            }
            /* Caps (v3.89): a WARM chip, or a second stream open at once, limits
             * each stream to STREAM_CAP_FPS. The second stream protects the
             * detector, which two full-rate streams starved. Re-evaluated every
             * check, so the viewer's choice returns when either cap clears. */
            int eff_fps = req_fps;
            bool capped = lvl == THERM_WARM || s_stream_clients > 1;
            if (capped && (req_fps == 0 || req_fps > STREAM_CAP_FPS)) eff_fps = STREAM_CAP_FPS;
            interval_us = eff_fps > 0 ? 1000000 / eff_fps : 0;
            s_stream_fps_eff = eff_fps;
        }
        camera_fb_t *fb = camera_grab();
        if (!fb) {
            ESP_LOGW(TAG, "stream: no frame from camera");
            break;
        }
        int hlen = snprintf(hdr, sizeof(hdr), STREAM_PART_HDR, (unsigned) fb->len);
        bool fail =
            httpd_resp_send_chunk(req, STREAM_BOUNDARY, sizeof(STREAM_BOUNDARY) - 1) != ESP_OK ||
            httpd_resp_send_chunk(req, hdr, hlen) != ESP_OK ||
            httpd_resp_send_chunk(req, (const char *) fb->buf, fb->len) != ESP_OK;
        camera_return(fb);
        if (fail) break;               /* client went away */
        /* Frame-rate cap (v3.88): hold each frame to its interval, so the send
         * work, and with it the WiFi heat, falls with the rate. Never less than
         * the 30 ms yield the stream has always had. */
        int64_t wait_us = interval_us > 0 ? interval_us - (esp_timer_get_time() - frame_t0) : 0;
        if (wait_us < 30000) wait_us = 30000;
        vTaskDelay(pdMS_TO_TICKS(wait_us / 1000)); /* yield to httpd */
    }

    httpd_resp_send_chunk(req, NULL, 0);
    httpd_req_async_handler_complete(req);
    s_stream_clients--;
    ESP_LOGI(TAG, "stream client disconnected (%d active)", s_stream_clients);
    vTaskDelete(NULL);
}

static void url_decode(char *s);

static esp_err_t h_stream(httpd_req_t *req)
{
    if (camera_asleep()) {                  /* night mode: the camera sleeps (v3.86) */
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"night mode\"}");
        return ESP_OK;
    }
    if (!camera_available()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "no camera detected");
        return ESP_OK;
    }
    if (s_stream_clients >= STREAM_MAX_CLIENTS) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "stream busy: max 2 concurrent clients");
        return ESP_OK;
    }
    /* Optional frame-rate cap, ?fps=N (v3.88). Anything outside 1..30, or no
     * parameter, is full rate. */
    int fps = 0;
    char q[48] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[8] = {0};
        if (httpd_query_key_value(q, "fps", v, sizeof(v)) == ESP_OK) {
            url_decode(v);
            fps = atoi(v);
        }
    }
    if (fps < 1 || fps > 30) fps = 0;

    float hot_c = 0;
    if (therm_sample(&hot_c) == THERM_HOT) {   /* refused while the chip is hot (v3.85) */
        char msg[96];
        snprintf(msg, sizeof(msg), "{\"error\":\"chip hot, stream paused\",\"tempC\":%.1f}", hot_c);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, msg);
        return ESP_OK;
    }

    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "async begin failed");
        return ESP_OK;
    }
    s_stream_clients++;
    /* Fill the arguments before the task exists: it may run at once. */
    stream_arg_t *sa = malloc(sizeof(*sa));
    if (!sa) {
        s_stream_clients--;
        httpd_req_async_handler_complete(copy);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory for stream task");
        return ESP_OK;
    }
    sa->req = copy;
    sa->fps = fps;
    if (xTaskCreate(stream_task, "stream", 6144, sa, 5, NULL) != pdPASS) {
        free(sa);
        s_stream_clients--;
        httpd_req_async_handler_complete(copy);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory for stream task");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "stream client connected (%d active)", s_stream_clients);
    return ESP_OK;
}

/* ── Handlers ───────────────────────────────────────────────────────────── */
/* The UI is ONE page whose behaviour is the inline script inside it, and it
 * shipped with NO cache headers at all - no Cache-Control, no ETag, no
 * Last-Modified. With nothing to go on a browser applies heuristic caching, so
 * after an OTA it can keep serving the OLD page: the firmware reports the new
 * version in /api/status while the tab still runs the previous release's
 * JavaScript. That is invisible from the device side and looks exactly like a
 * broken feature - a new control does nothing, or an old behaviour persists -
 * which is precisely how it was found (v3.20).
 *
 * no-cache (revalidate before reuse), NOT no-store (never keep a copy): the
 * page is ~140 KB of flash with no per-request content, so a 304 on reload is
 * the cheap outcome, and a box that briefly drops off WiFi can still render
 * from cache instead of showing nothing. */
static void no_cache(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, must-revalidate");
}

static esp_err_t h_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    no_cache(req);
    /* Portal mode: whatever the user opens lands on the setup page */
    httpd_resp_sendstr(req, wifi_in_portal_mode() ? WIFI_SETUP_HTML : INDEX_HTML);
    return ESP_OK;
}

static esp_err_t h_wifi_setup(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    no_cache(req);
    httpd_resp_sendstr(req, WIFI_SETUP_HTML);
    return ESP_OK;
}

/* In-place decode of application/x-www-form-urlencoded text: '+' becomes a
 * space and %XX becomes the encoded byte. Without this, any SSID or password
 * containing a space or symbol is saved in encoded form and the device
 * reboots into a connect-fail/portal loop (RemoteStart v1.29 lesson). */
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        int hi, lo;
        if (*s == '+') { *o++ = ' '; s++; }
        else if (*s == '%' && (hi = hexval(s[1])) >= 0 && (lo = hexval(s[2])) >= 0) {
            *o++ = (char) (hi * 16 + lo);
            s += 3;
        } else *o++ = *s++;
    }
    *o = '\0';
}

static void form_field(const char *body, const char *key, char *out, size_t olen);

/* POST /wifi-save — credentials from the portal form / WiFi tab */
static esp_err_t h_wifi_save(httpd_req_t *req)
{
    char body[384] = {0};
    int  len = MIN(req->content_len, (int) sizeof(body) - 1);
    httpd_req_recv(req, body, len);

    /* The portal form sends mode=dhcp|static (plus ip/mask/gw/dns when static).
     * The WiFi tab does not send mode, so its save leaves the IP config alone. */
    bool has_mode = strstr(body, "&mode=") != NULL || strncmp(body, "mode=", 5) == 0;
    if (has_mode) {
        char mode[12] = {0}, ip[16] = {0}, mask[16] = {0}, gw[16] = {0}, dns[16] = {0};
        form_field(body, "mode=", mode, sizeof(mode));
        form_field(body, "ip=",   ip,   sizeof(ip));
        form_field(body, "mask=", mask, sizeof(mask));
        form_field(body, "gw=",   gw,   sizeof(gw));
        form_field(body, "dns=",  dns,  sizeof(dns));
        bool is_static = (strcmp(mode, "static") == 0);
        esp_ip4_addr_t a;
        if (is_static &&
            (esp_netif_str_to_ip4(ip, &a) != ESP_OK ||
             esp_netif_str_to_ip4(mask, &a) != ESP_OK ||
             (gw[0]  && esp_netif_str_to_ip4(gw,  &a) != ESP_OK) ||
             (dns[0] && esp_netif_str_to_ip4(dns, &a) != ESP_OK))) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid IPv4 address");
            return ESP_OK;
        }
        g_ipcfg_static = is_static;
        if (is_static) {
            strlcpy(g_ipcfg_ip,   ip,   sizeof(g_ipcfg_ip));
            strlcpy(g_ipcfg_mask, mask, sizeof(g_ipcfg_mask));
            strlcpy(g_ipcfg_gw,   gw,   sizeof(g_ipcfg_gw));
            strlcpy(g_ipcfg_dns,  dns,  sizeof(g_ipcfg_dns));
        }
    }

    char *sp = strstr(body, "ssid=");
    char *pp = strstr(body, "pass=");
    if (sp) {
        sp += 5;
        char *end = strchr(sp, '&');
        if (end) *end = '\0';
        strlcpy(g_new_ssid, sp, sizeof(g_new_ssid));
        if (end) *end = '&';
    }
    if (pp) {
        pp += 5;
        char *end = strchr(pp, '&');
        if (end) *end = '\0';
        strlcpy(g_new_pass, pp, sizeof(g_new_pass));
    }
    url_decode(g_new_ssid);
    url_decode(g_new_pass);

    /* slot=1 saves the alternative network (alt1); default 0 = primary. The
     * portal form omits it, so absent ⇒ primary. */
    char *slp = strstr(body, "slot=");
    g_new_slot = (slp && slp[5] == '1') ? WIFI_SLOT_ALT : WIFI_SLOT_PRIMARY;

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><html><body style='font-family:Arial;background:#16281c;color:#eee;"
        "display:flex;justify-content:center;align-items:center;min-height:100vh'>"
        "<div style='text-align:center'><h2 style='color:#7fc98b'>Saved!</h2>"
        "<p>Applying and rebooting…</p></div></body></html>");

    g_wifi_save_requested = true;
    return ESP_OK;
}

/* GET /api/wificfg — configured network names (primary + alt1) and the AP the
 * device is currently associated with, for the WiFi tab (FSD §4.7). Passwords
 * are never returned. */
/* Guard every JSON reply against its own buffer.
 *
 * snprintf() returns what it WOULD have written, not what it did. So when a
 * reply is clipped, `n` comes back LARGER than the buffer — and the emitters
 * below hand `n` straight to httpd_resp_send(). That reads past the end of the
 * buffer and ships whatever follows it in memory to an unauthenticated LAN
 * client. Clamping is therefore not tidiness, it closes an out-of-bounds read.
 *
 * The log line matters just as much. A truncated reply is also invalid JSON,
 * which takes down whichever tab or integration consumes it — a clipped
 * /api/settings kills the whole Settings tab, a clipped Home Assistant state
 * turns every entity "unknown" at once — and nothing else anywhere says why.
 * Four of these buffers were grown by hand in a single week purely by eyeball;
 * this is what makes the next overflow announce itself instead of hiding. */
static int json_fit(const char *what, int n, size_t cap)
{
    if (n < 0) return 0;
    if (n >= (int) cap) {
        ESP_LOGE(TAG, "%s: JSON TRUNCATED — needed %d bytes, buffer is %u. "
                      "Reply is malformed; grow the buffer.",
                 what, n, (unsigned) cap);
        return (int) cap - 1;          /* never hand httpd a length past the end */
    }
    return n;
}

static void json_escape(char *dst, size_t dsz, const char *src)
{
    size_t j = 0;
    for (size_t k = 0; src[k] && j + 2 < dsz; k++) {
        unsigned char c = src[k];
        if (c == '"' || c == '\\') dst[j++] = '\\';
        if (c >= 0x20) dst[j++] = c;
    }
    dst[j] = '\0';
}

static esp_err_t h_wificfg(httpd_req_t *req)
{
    char conn[33] = {0};
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) strlcpy(conn, (char *) ap.ssid, sizeof(conn));

    /* Same lookup as h_status, so the WiFi tab and the header show one address. */
    char ip[16] = "";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK)
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));

    char p[70], a[70], c[70];
    json_escape(p, sizeof(p), wifi_configured_ssid(WIFI_SLOT_PRIMARY));
    json_escape(a, sizeof(a), wifi_configured_ssid(WIFI_SLOT_ALT));
    json_escape(c, sizeof(c), conn);

    char buf[320];   /* two 69-char SSIDs + the IP: 256 clipped in the worst case */
    int n = snprintf(buf, sizeof(buf),
        "{\"primary\":\"%s\",\"alt\":\"%s\",\"connected\":\"%s\",\"ip\":\"%s\",\"txPow\":%u}",
        p, a, c, ip, (unsigned) g_settings.wifi_tx_qdbm);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* POST /api/wifipower — sets the radio power step (FSD §4.9) and applies it at
 * once. Form field txpow= holds the quarter-dBm value (84, 68, 52, 40 or 28).
 * No reboot: the radio keeps its connection while the power changes. */
static esp_err_t h_wifipow_save(httpd_req_t *req)
{
    char body[32] = {0};
    int  len = MIN(req->content_len, (int) sizeof(body) - 1);
    if (len > 0) httpd_req_recv(req, body, len);
    char v[8] = "";
    form_field(body, "txpow=", v, sizeof(v));
    int q = atoi(v);
    httpd_resp_set_type(req, "application/json");
    if (q <= 0 || q > 255 || !settings_tx_power_valid((uint8_t) q)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad power step\"}");
        return ESP_OK;
    }
    g_settings.wifi_tx_qdbm = (uint8_t) q;
    esp_err_t err = settings_save();
    esp_err_t txe = wifi_apply_tx_power();
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":%s,\"txPow\":%d}",
             (err == ESP_OK && txe == ESP_OK) ? "true" : "false", q);
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

/* Best visits (Stats tab, "Best visits", §3.4). The reply grows with the number
 * of species, so it is streamed in pieces rather than built in one buffer. */
static esp_err_t send_fmt(httpd_req_t *req, const char *fmt, ...)
{
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return ESP_FAIL;
    return httpd_resp_send_chunk(req, buf, json_fit(__func__, n, sizeof(buf)));
}

/* GET /api/stats/best?year=YYYY — the two best visits of each species in that
 * year; year=0 (or no year) is all time. The reply also lists every year that
 * has a visit log, for the picker. */
static esp_err_t h_stats_best(httpd_req_t *req)
{
    char query[48] = {0}, val[8] = {0};
    int year = 0;
    httpd_req_get_url_query_str(req, query, sizeof(query));
    if (httpd_query_key_value(query, "year", val, sizeof(val)) == ESP_OK) {
        url_decode(val);
        year = atoi(val);
    }
    httpd_resp_set_type(req, "application/json");
    if (year != 0 && (year < 1970 || year > 2999)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"err\":\"year\"}");
    }

    best_t *b = heap_caps_malloc(sizeof(best_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return httpd_resp_send_500(req);
    stats_best_visits(b, year);

    send_fmt(req, "{\"year\":%d,\"overflow\":%u,\"years\":[", year, (unsigned) b->overflow);
    for (int i = 0; i < b->year_count; i++)
        send_fmt(req, "%s%d", i ? "," : "", b->years[i]);
    send_fmt(req, "],\"species\":[");
    for (int i = 0; i < b->sp_count; i++) {
        const best_species_t *s = &b->sp[i];
        char name[80], latin[96];
        json_escape(name, sizeof(name), s->name);
        json_escape(latin, sizeof(latin), s->latin);
        send_fmt(req, "%s{\"sp\":\"%s\",\"latin\":\"%s\",\"n\":%u,\"first\":\"%.19s\",\"last\":\"%.19s\",\"v\":[",
                 i ? "," : "", name, latin, (unsigned) s->n, s->first, s->last);
        for (int k = 0; k < s->nv; k++) {
            const best_visit_t *v = &s->v[k];
            char file[136];
            json_escape(file, sizeof(file), v->file);
            send_fmt(req, "%s{\"f\":\"%s\",\"ts\":\"%.19s\",\"pct\":%u,\"c\":%s}",
                     k ? "," : "", file, v->ts, (unsigned) v->conf,
                     v->confirmed ? "true" : "false");
        }
        send_fmt(req, "]}");
    }
    send_fmt(req, "]}");
    free(b);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* GET /api/coredump — the panic core dump kept in the `coredump` partition.
 * It is written only on a panic, and NO_OVERWRITE keeps the first one until it
 * is erased. The reply is the raw partition image: decode it with
 * `idf.py coredump-info -c <file> build/BirdBox.elf`, using the ELF of the SAME
 * release that panicked. 404 + {"present":false} when there is no dump. */
static esp_err_t h_coredump(httpd_req_t *req)
{
    size_t addr = 0, size = 0;
    const esp_partition_t *part = NULL;
    if (esp_core_dump_image_get(&addr, &size) == ESP_OK && size > 0)
        part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                        ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!part) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"present\":false}");
    }
    if (size > part->size) size = part->size;

    const size_t chunk = 4096;
    uint8_t *buf = heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"birdbox-coredump.bin\"");
    esp_err_t err = ESP_OK;
    for (size_t off = 0; off < size && err == ESP_OK; off += chunk) {
        size_t n = size - off < chunk ? size - off : chunk;
        err = esp_partition_read(part, off, buf, n);
        if (err == ESP_OK) err = httpd_resp_send_chunk(req, (const char *) buf, n);
    }
    free(buf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "coredump: read/send failed at %d", (int) err);
        return ESP_FAIL;               /* headers already sent; httpd drops the socket */
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* POST /api/coredump/erase — clears the stored dump so the next panic is kept. */
static esp_err_t h_coredump_erase(httpd_req_t *req)
{
    esp_err_t err = esp_core_dump_image_erase();
    httpd_resp_set_type(req, "application/json");
    if (err != ESP_OK) {
        char buf[48];
        int n = snprintf(buf, sizeof(buf), "{\"ok\":false,\"err\":%d}", (int) err);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* GET /api/portal-status — first-boot portal credential-verify result, so the
 * setup page can show the box's DHCP IP before it reboots onto the LAN
 * (FSD §4.4). state: idle|pending|connected|failed; ip valid when connected. */
static esp_err_t h_portal_status(httpd_req_t *req)
{
    char ip[16] = {0};
    wifi_portal_state_t st = wifi_portal_status(ip, sizeof(ip));
    const char *s = st == WIFI_PORTAL_CONNECTED ? "connected"
                  : st == WIFI_PORTAL_FAILED    ? "failed"
                  : st == WIFI_PORTAL_PENDING   ? "pending" : "idle";
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "{\"state\":\"%s\",\"ip\":\"%s\"}", s, ip);
    /* The setup page falls back to http://birdbox.local/api/portal-status once
     * the phone is back on the home network, so this one reply must be readable
     * cross-origin. It carries only the verify state and the address. */
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* POST /api/portal-confirm — the setup page's Reboot now button (1.5.27). Only
 * a verified portal acts on it; anywhere else it is a no-op. */
static esp_err_t h_portal_confirm(httpd_req_t *req)
{
    wifi_portal_confirm();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* 404 handler (1.5.27). In portal mode every unknown path redirects to the
 * setup page. Phones probe a known URL after joining (generate_204,
 * hotspot-detect.html and similar); the redirect makes them offer the sign-in
 * page. Outside the portal it is an ordinary 404. */
static esp_err_t h_not_found(httpd_req_t *req, httpd_err_code_t err)
{
    (void) err;
    if (wifi_in_portal_mode()) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
}

/* GET /api/scan — WiFi scan, JSON array (works in STA and APSTA/portal) */
static esp_err_t h_scan(httpd_req_t *req)
{
    wifi_scan_config_t scfg = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 120,
        .scan_time.active.max = 300,
    };
    esp_wifi_scan_start(&scfg, true);

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    if (count > 20) count = 20;

    wifi_ap_record_t *recs = count ? malloc(count * sizeof(wifi_ap_record_t)) : NULL;
    if (recs) esp_wifi_scan_get_ap_records(&count, recs);
    else count = 0;

    char *buf = malloc((int) count * 140 + 8);
    if (!buf) {
        free(recs);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }

    strcpy(buf, "[");
    bool first = true;
    for (int i = 0; i < (int) count; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        char esc[70] = {0};
        int j = 0;
        for (int k = 0; recs[i].ssid[k] && k < 32 && j < 66; k++) {
            unsigned char c = recs[i].ssid[k];
            if (c == '"' || c == '\\') esc[j++] = '\\';
            if (c >= 0x20) esc[j++] = c;
        }
        char entry[140];
        snprintf(entry, sizeof(entry), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%d}",
                 first ? "" : ",", esc, recs[i].rssi, (int) recs[i].authmode);
        strcat(buf, entry);
        first = false;
    }
    strcat(buf, "]");
    free(recs);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    free(buf);
    return ESP_OK;
}

/* POST /api/time — set the clock from the connecting browser when SNTP hasn't
 * synced (offline / NTP-blocked network, FSD §3.4). Body: epoch=<UTC seconds>.
 * Only sets the clock while it's unsynced (year < 2020), so a browser with a
 * wrong clock can't override an authoritative SNTP time. Does NOT re-base
 * captures already stranded in /captures/no-date/ — that migration was removed
 * in 2cdc828 after it caused FATFS rename data loss; they stay there. The web
 * UI calls this on load and before every snapshot. If SNTP later syncs for
 * real, wifi.c's sync_cb calls web_server_note_ntp_sync() to clear the
 * "manual" clockSrc this function sets below. */
static esp_err_t h_time_set(httpd_req_t *req)
{
    char body[48] = {0};
    int len = MIN(req->content_len, (int) sizeof(body) - 1);
    if (len > 0) httpd_req_recv(req, body, len);
    char *ep = strstr(body, "epoch=");
    long long epoch = ep ? atoll(ep + 6) : 0;

    time_t now = time(NULL);
    struct tm tmn;
    localtime_r(&now, &tmn);
    bool already = (tmn.tm_year + 1900 >= 2020);
    bool set = false;

    if (!already && epoch > 1672531200LL) {   /* sane: after 2023-01-01 */
        struct timeval tv = { .tv_sec = (time_t) epoch, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        setenv("TZ", g_settings.timezone, 1);   /* re-apply after clock set so
                                                   DST/offset resolve correctly */
        tzset();
        set = true;
        s_clock_manual = true;
        ESP_LOGI(TAG, "clock set from browser (epoch %lld) — SNTP had not synced", epoch);
    }

    char buf[64];
    int n = snprintf(buf, sizeof(buf), "{\"set\":%s,\"synced\":%s}",
                     set ? "true" : "false", (already || set) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* POST /api/focus — one-shot refocus, the Settings "Focus now" button (FSD §5).
 * Replies plain text because the button just echoes it into a status span.
 * Blocks up to ~2 s inside camera_focus_now() waiting for the lens to settle;
 * that is the sensor's own AF timeout, not a poll loop of ours. */
static esp_err_t h_focus(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    esp_err_t err = camera_focus_now();
    if (err == ESP_ERR_NOT_SUPPORTED) {
        /* Either an OV2640, or an OV5640 whose AF firmware never loaded, or
         * focus is simply switched off — all three mean "nothing to do here",
         * and none of them is a server error. */
        httpd_resp_sendstr(req, "this camera has no autofocus");
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_sendstr(req, "no camera");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, camera_focus_locked() ? "focus locked"
                                                  : "focus attempted, no lock");
    return ESP_OK;
}

/* POST /api/capture — manual snapshot to SD (FSD §6) */
static esp_err_t h_capture(httpd_req_t *req)
{
    if (!camera_available()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"error\":\"no camera\"}");
        return ESP_OK;
    }
    if (!storage_sd_present()) {
        httpd_resp_set_status(req, "507 Insufficient Storage");
        httpd_resp_sendstr(req, "{\"error\":\"no SD card\"}");
        return ESP_OK;
    }

    camera_fb_t *fb = camera_grab();
    if (!fb) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no frame");
        return ESP_OK;
    }
    char path[96] = {0};
    esp_err_t err = storage_save_jpeg(fb->buf, fb->len, path, sizeof(path));
    unsigned bytes = fb->len;
    camera_return(fb);

    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed");
        return ESP_OK;
    }
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"path\":\"%s\",\"bytes\":%u}", path, bytes);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* Largest frame or box kept in RAM for a focus crop (RGB888). */
#define FOCUS_BOX_MAX_BYTES (4u * 1024u * 1024u)

/* Full-frame decode of a box crop (FSD v3.84). Decodes the whole frame at native
 * resolution and copies the box out, so it needs the frame to fit in
 * FOCUS_BOX_MAX_BYTES. QSXGA frames do not fit and are refused (413). */
static esp_err_t focus_box_decode(const uint8_t *jpeg, size_t len,
                                  int xp, int yp, int wp, int hp,
                                  uint8_t **crop_out, int *cw_out, int *ch_out)
{
    esp_jpeg_image_cfg_t cfg = {};
    cfg.indata = (uint8_t *) jpeg; cfg.indata_size = len;
    cfg.out_format = JPEG_IMAGE_FORMAT_RGB888;
    esp_jpeg_image_output_t info = {};
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK || !info.width || !info.height)
        return ESP_FAIL;
    int fw = info.width, fh = info.height;
    size_t full = (size_t) fw * fh * 3;
    if (full > FOCUS_BOX_MAX_BYTES) return ESP_ERR_NO_MEM;
    uint8_t *rgb = (uint8_t *) heap_caps_malloc(full + 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rgb) return ESP_ERR_NO_MEM;
    cfg.outbuf = rgb; cfg.outbuf_size = full + 16; cfg.out_scale = JPEG_IMAGE_SCALE_0;
    esp_jpeg_image_output_t dec = {};
    if (esp_jpeg_decode(&cfg, &dec) != ESP_OK) { free(rgb); return ESP_FAIL; }

    focus_rect_t r = focus_rect_from_permille(xp, yp, wp, hp, fw, fh);
    if (!focus_rect_clamp(&r, fw, fh)) { free(rgb); return ESP_ERR_INVALID_ARG; }
    int cw = r.x1 - r.x0, ch = r.y1 - r.y0;
    uint8_t *crop = (uint8_t *) heap_caps_malloc((size_t) cw * ch * 3,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!crop) { free(rgb); return ESP_ERR_NO_MEM; }
    for (int y = 0; y < ch; y++)
        memcpy(crop + (size_t) y * cw * 3,
               rgb + ((size_t) (r.y0 + y) * fw + r.x0) * 3, (size_t) cw * 3);
    free(rgb);
    *crop_out = crop; *cw_out = cw; *ch_out = ch;
    return ESP_OK;
}

/* Whole-frame overview for the score-only snapshot (json=1 on the full frame).
 * Decodes at the smallest scale that fits FOCUS_BOX_MAX_BYTES. */
static esp_err_t focus_overview_decode(const uint8_t *jpeg, size_t len,
                                       uint8_t **rgb_out, int *ow, int *oh)
{
    esp_jpeg_image_cfg_t cfg = {};
    cfg.indata = (uint8_t *) jpeg; cfg.indata_size = len;
    cfg.out_format = JPEG_IMAGE_FORMAT_RGB888;
    esp_jpeg_image_output_t info = {};
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK || !info.width || !info.height)
        return ESP_FAIL;
    int scale = 0, w = info.width, h = info.height;
    while (scale < 3 && (size_t) w * h * 3 > FOCUS_BOX_MAX_BYTES) { w >>= 1; h >>= 1; scale++; }
    if ((size_t) w * h * 3 > FOCUS_BOX_MAX_BYTES) return ESP_ERR_NO_MEM;
    size_t sz = (size_t) w * h * 3;
    uint8_t *rgb = (uint8_t *) heap_caps_malloc(sz + 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rgb) return ESP_ERR_NO_MEM;
    cfg.outbuf = rgb; cfg.outbuf_size = sz + 16; cfg.out_scale = (esp_jpeg_image_scale_t) scale;
    esp_jpeg_image_output_t dec = {};
    if (esp_jpeg_decode(&cfg, &dec) != ESP_OK) { free(rgb); return ESP_FAIL; }
    *rgb_out = rgb; *ow = dec.width; *oh = dec.height;
    return ESP_OK;
}

/* GET /api/focus-crop?x=&y=&w=&h=[&json=1] — manual-focus aid (FSD §5, v3.81,
 * revised v3.84). x,y,w,h are a box in per-mille (0..1000) of the frame, so the
 * page needs no sensor size. The whole frame (0,0,1000,1000) without json is the
 * camera's own JPEG, sent unchanged, so the snapshot is as fast as a capture. A
 * box is decoded at native resolution and returned as JPEG (quality 90) with the
 * sharpness score in X-Focus-Score; json=1 returns only {"score","w","h"} for a
 * live meter. Nothing is written to the SD card. */
static esp_err_t h_focus_crop(httpd_req_t *req)
{
    char q[160] = {0}, v[16];
    int xp = -1, yp = -1, wp = -1, hp = -1;
    bool want_json = false;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "x", v, sizeof(v)) == ESP_OK) xp = atoi(v);
        if (httpd_query_key_value(q, "y", v, sizeof(v)) == ESP_OK) yp = atoi(v);
        if (httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK) wp = atoi(v);
        if (httpd_query_key_value(q, "h", v, sizeof(v)) == ESP_OK) hp = atoi(v);
        want_json = httpd_query_key_value(q, "json", v, sizeof(v)) == ESP_OK && v[0] == '1';
    }
    if (xp < 0 || yp < 0 || wp <= 0 || hp <= 0 || xp + wp > 1000 || yp + hp > 1000) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "box must be per-mille x,y,w,h inside 0..1000");
        return ESP_OK;
    }
    if (!camera_available()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"error\":\"no camera\"}");
        return ESP_OK;
    }

    camera_exposure_lock_touch();        /* the focus page is still looking */
    camera_fb_t *fb = camera_grab();
    if (!fb) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no frame");
        return ESP_OK;
    }

    bool whole = xp == 0 && yp == 0 && wp == 1000 && hp == 1000;
    if (whole && !want_json) {           /* the snapshot: the camera's JPEG, unchanged */
        httpd_resp_set_type(req, "image/jpeg");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_send(req, (const char *) fb->buf, (ssize_t) fb->len);
        camera_return(fb);
        return ESP_OK;
    }

    /* Decode while the JPEG buffer is still ours, then give the frame back. */
    uint8_t *img = NULL;
    int iw = 0, ih = 0;
    esp_err_t err = whole
        ? focus_overview_decode(fb->buf, fb->len, &img, &iw, &ih)
        : focus_box_decode(fb->buf, fb->len, xp, yp, wp, hp, &img, &iw, &ih);
    camera_return(fb);
    if (err == ESP_ERR_NO_MEM) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        httpd_resp_sendstr(req, "{\"error\":\"frame too large to crop here: use HD, or select a smaller area\"}");
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "box too small");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "decode failed");
        return ESP_OK;
    }

    size_t n = (size_t) iw * ih;
    uint8_t *gray = (uint8_t *) heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!gray) {
        free(img);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }
    focus_rgb_to_gray(img, n, gray);
    uint32_t score = focus_score_gray(gray, iw, ih);
    free(gray);

    if (want_json) {
        char js[96];
        snprintf(js, sizeof(js), "{\"score\":%u,\"w\":%d,\"h\":%d}", (unsigned) score, iw, ih);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_sendstr(req, js);
        free(img);
        return ESP_OK;
    }

    uint8_t *jb = NULL;
    size_t jl = 0;
    bool ok = fmt2jpg(img, n * 3, iw, ih, PIXFORMAT_RGB888, 90, &jb, &jl);
    free(img);
    if (!ok || !jb) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_OK;
    }
    char sc[16];
    snprintf(sc, sizeof(sc), "%u", (unsigned) score);
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Focus-Score", sc);
    httpd_resp_send(req, (const char *) jb, (ssize_t) jl);
    free(jb);
    return ESP_OK;
}

/* POST /api/focus-lock?on=1|0 — exposure lock for the focus panel (FSD §5,
 * v3.83). on=1 freezes exposure and gain; it lapses by itself 60 s after the
 * last /api/focus-crop, and on=0 releases it at once. OV5640 only. */
static esp_err_t h_focus_lock(httpd_req_t *req)
{
    char q[32] = {0}, v[8] = {0};
    bool on = false;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK)
        on = v[0] == '1';
    esp_err_t e = camera_exposure_lock(on);
    if (e == ESP_ERR_NOT_SUPPORTED) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "exposure lock needs the OV5640");
        return ESP_OK;
    }
    if (e != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sensor write failed");
        return ESP_OK;
    }
    char js[48];
    snprintf(js, sizeof(js), "{\"locked\":%s}", camera_exposure_locked() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, js);
    return ESP_OK;
}

/* GET /captures/... — static serving of stored JPEGs from SD (FSD §6) */
static esp_err_t h_captures_file(httpd_req_t *req)
{
    if (!storage_sd_present()) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no SD card");
        return ESP_OK;
    }
    if (strstr(req->uri, "..") || strlen(req->uri) > 120) {   /* no traversal out of /sd */
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_OK;
    }

    /* The URI is the LOGICAL path; the bytes live in an hour bucket since v3.41
     * and this resolves either layout, so links saved before the change still
     * open. Falls back to a literal open for anything outside /captures. */
    char path[192];
    FILE *f = storage_capture_fopen_logical(req->uri, "rb");
    if (!f) {
        snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "%.120s", req->uri);
        f = fopen(path, "rb");
    }
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "image/jpeg");
    char *buf = malloc(4096);
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }
    size_t n;
    /* NOT a json_fit() site: this is a raw file read, `n` is an fread count and
     * `buf` is a heap pointer, so sizeof(buf) would be the pointer width and
     * clamp every JPEG to a few bytes. Only snprintf-derived lengths need the
     * guard. */
    while ((n = fread(buf, 1, 4096, f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) break;
    }
    free(buf);
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* GET /i18n.txt — the UI language cross-reference (main/i18n.txt, embedded at
 * build). The page fetches and parses it client-side when a non-English
 * language is selected; missing entries silently stay English (v2.72). */
extern const char i18n_txt_start[] asm("_binary_i18n_txt_start");
extern const char i18n_txt_end[]   asm("_binary_i18n_txt_end");
static esp_err_t h_i18n(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, i18n_txt_start, i18n_txt_end - i18n_txt_start);
    return ESP_OK;
}

/* storage_capture_foreach() returns the count itself, so counting needs no
 * per-file work — this exists only to satisfy the callback signature. */
static void gal_count_cb(const char *name, void *ctx) { (void) name; (void) ctx; }


/* GET /api/days — capture day-folders with file counts (Gallery tab).
 * Chunked JSON so a card full of days never needs one big buffer.
 * The counts come from storage's maintained cache (v3.45); walking every
 * day's directory per request cost ~9 s and blocked every request behind it.
 * ?names=1 skips counts altogether for callers that only list dates (Stats). */
static esp_err_t h_days(httpd_req_t *req)
{
    char q[32] = {0}, nm[4] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK)
        httpd_query_key_value(q, "names", nm, sizeof(nm));
    bool names_only = (nm[0] == '1');
    httpd_resp_set_type(req, "application/json");
    DIR *d = storage_sd_present() ? opendir(STORAGE_MOUNT_POINT "/captures") : NULL;
    if (!d) {
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }
    httpd_resp_send_chunk(req, "[", 1);
    struct dirent *e;
    bool first = true;
    while ((e = readdir(d)) != NULL) {
        if (e->d_type != DT_DIR || e->d_name[0] == '.') continue;
        char item[112];
        int len;
        if (names_only) {
            len = snprintf(item, sizeof(item), "%s{\"d\":\"%.64s\"}",
                           first ? "" : ",", e->d_name);
        } else {
            /* Both layouts (flat pre-v3.41 + hour buckets), cached (v3.45). */
            int n = storage_capture_count(e->d_name);
            len = snprintf(item, sizeof(item), "%s{\"d\":\"%.64s\",\"n\":%d}",
                           first ? "" : ",", e->d_name, n);
        }
        httpd_resp_send_chunk(req, item, len);
        first = false;
    }
    closedir(d);
    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Gallery event labels (§3.4): the visit log records each event's first frame
 * + species, so join that to the day's image files to badge event thumbnails
 * with their identification. Only first frames match (one log row per event);
 * follow-up frames stay unlabeled. */
/* Max visit-log rows loaded per gallery day. Every row past the cap is silently
 * dropped, and since the month's log is read front-to-back the dropped rows are
 * always the day's NEWEST — so a just-set label on a recent image reverted to
 * "unclassified" in the gallery even though it was saved and in the export
 * (v1.95; the 1200 cap was hit dead-on by a 2527-capture day). Relabel/copy-last
 * APPEND a row per no-row frame, so the row count reaches one per capture: the
 * cap must exceed a whole day's captures, not its events. Sized well past that.
 * Match is O(files×labels) but only on an occasional gallery load. */
#define GAL_MAX_LABELS  6000
/* Distinct localized species names per day — a handful in practice. Interning
 * them keeps a label at 35 bytes instead of ~104, which is what buys the cap
 * above at ~210 KB of PSRAM (too big for internal heap; largest free PSRAM
 * block is ~550 KB). GAL_SPI_NONE = no name (pool full): state still stands. */
#define GAL_MAX_SPECIES 96
#define GAL_SPI_NONE    0xFF
/* Per-frame iNat scores ("latin=pct;...") for an event's primary row (v2.29),
 * held out-of-line so the 6000-entry label table doesn't grow by the string —
 * only the ~event-count rows carry one. Longer (10-frame) strings truncate. */
#define GAL_MAX_PF      512
#define GAL_PF_LEN      176
#define GAL_PF_NONE     0xFFFF
/* base holds the capture filename ("YYYY-MM-DD_HH-MM-SS-mmm.jpg", 27 chars);
 * it was [16] — sized for the pre-v1.30 "HHMMSS.jpg" names — so every
 * millisecond-era basename truncated to 15 chars and never matched its file,
 * silently blanking all gallery species badges until v1.53. */
/* state: 0 = unclassified (no real species — sentinel "no bird"/"Unidentified"
 * row, or no row at all), 1 = classified by the model (a real species, latin
 * non-empty, not yet human-confirmed), 2 = human-confirmed (corrected set —
 * whether the user accepted the model's guess or typed their own). §3.4/v1.59 */
/* src: engine that produced the label — 0 none/legacy, 1 nordic, 2 claude,
 * 3 iNat (§3.2.3 cascade provenance). */
typedef struct { char base[32]; uint8_t spi; uint8_t pct; uint8_t state; uint8_t src;
                 uint16_t pfi; } gal_label_t;
typedef struct {
    int n, nsp, npf;
    char sp[GAL_MAX_SPECIES][72];
    char pf[GAL_MAX_PF][GAL_PF_LEN];
    gal_label_t l[GAL_MAX_LABELS];
} gal_tab_t;

/* corrected(5) non-empty is exactly states 2/4/5/6 (see gal_build_labels). */
static inline bool gal_confirmed(uint8_t state)
{
    return state == 2 || state >= 4;
}

/* Species-name pool: returns the index of `sp`, adding it if new. */
static uint8_t gal_intern(gal_tab_t *t, const char *sp)
{
    for (int i = 0; i < t->nsp; i++)
        if (strcmp(t->sp[i], sp) == 0) return (uint8_t) i;
    if (t->nsp >= GAL_MAX_SPECIES) return GAL_SPI_NONE;
    strlcpy(t->sp[t->nsp], sp, sizeof(t->sp[0]));
    return (uint8_t) t->nsp++;
}

/* CSV fields are split by csv_next_field() (csv_field.c, unit-tested): the
 * same in-place scanner the stats use, kept in ONE place. */

/* Fills t->l[] (up to GAL_MAX_LABELS) with basename -> localized species for
 * the given capture date, read from that month's visit log; returns the count. */
static int gal_build_labels(const char *date, gal_tab_t *t)
{
    if (!storage_sd_present()) return 0;
    char logpath[64];   /* per-day file (v2.07); helper handles the no-date case */
    storage_visit_log_path(date, logpath, sizeof(logpath));
    FILE *fp = fopen(logpath, "r");
    if (!fp) return 0;

    char match[48];
    snprintf(match, sizeof(match), "/captures/%.20s/", date);

    int count = 0;
    char line[768];   /* past the longest row incl. roi/top3/per-frame (v2.29) — a
                         split row's tail would otherwise parse as a bogus extra row */
    bool header = true;
    while (fgets(line, sizeof(line), fp) && count < GAL_MAX_LABELS) {
        if (header) { header = false; continue; }
        if (line[0] == '\0' || line[0] == '\n') continue;
        char *p = line;
        csv_next_field(&p);                        /* timestamp */
        char *species   = csv_next_field(&p);
        char *conf      = csv_next_field(&p);
        csv_next_field(&p);                        /* frames */
        char *first     = csv_next_field(&p);
        char *corrected = csv_next_field(&p);
        char *latin     = csv_next_field(&p);
        csv_next_field(&p);                        /* roi (col 8) */
        csv_next_field(&p);                        /* top3 (col 9, ';'-separated, no comma) */
        char *source    = csv_next_field(&p);      /* provenance (col 10, may be empty) */
        char *pf        = csv_next_field(&p);      /* per-frame scores (col 11, may be empty) */
        if (!species[0] || !first[0]) continue;
        char *base = strstr(first, match);         /* only this day's frames */
        if (!base) continue;
        base += strlen(match);
        if (!base[0] || strchr(base, '/')) continue;
        /* State before corrected-wins swap. Seven per-image states (§3.4/v1.76):
         *   4 confirmed no-bird — human verified the frame is empty (corrected ==
         *     "no bird"); a ground-truth negative for the retrain.
         *   5 other/not-a-bird — human tagged a non-bird subject (cat, sheep;
         *     corrected == "other"); exports as an `other/` HARD NEGATIVE distractor,
         *     kept distinct from empty-frame no-bird.
         *   6 unknown/bad-bird — a bird IS present but is unidentifiable or too
         *     blurry to use (corrected == "unknown"); EXCLUDED from the export — a
         *     bird can never be a hard negative, and it has no usable species label.
         *   2 confirmed species — human set a real label (corrected, not a sentinel).
         *   1 classified — model decided a real species (latin present), unverified.
         *   3 no-bird — model's confident "no bird" call, not yet reviewed (often a
         *     missed bird on this domain-mismatched model, so its own review bucket).
         *   0 unclassified — "Unidentified bird"/no-row frames. */
        t->l[count].state = (corrected[0] && strcmp(corrected, "no bird") == 0) ? 4
                          : (corrected[0] && strcmp(corrected, "other")   == 0) ? 5
                          : (corrected[0] && strcmp(corrected, "unknown") == 0) ? 6
                          : corrected[0] ? 2
                          : latin[0]      ? 1
                          : strcmp(species, "no bird") == 0 ? 3 : 0;
        if (corrected[0]) species = corrected;   /* user label wins; latin column
                                                    holds its binomial since v1.51 */
        strlcpy(t->l[count].base, base, sizeof(t->l[count].base));
        char loc[72];
        species_localize(species, latin, g_settings.lang, loc, sizeof(loc));
        t->l[count].spi = gal_intern(t, loc);
        t->l[count].pct = (uint8_t) atoi(conf);
        t->l[count].src = strcmp(source, "nordic") == 0 ? 1
                        : strcmp(source, "claude") == 0 ? 2
                        : strcmp(source, "inat")   == 0 ? 3
                        : strcmp(source, "gemini") == 0 ? 4
                        : strcmp(source, "inatcv") == 0 ? 5 : 0;
        t->l[count].pfi = GAL_PF_NONE;
        if (pf[0] && t->npf < GAL_MAX_PF) {        /* stash the per-frame scores */
            strlcpy(t->pf[t->npf], pf, sizeof(t->pf[0]));
            t->l[count].pfi = (uint16_t) t->npf++;
        }
        count++;
    }
    if (count >= GAL_MAX_LABELS)
        ESP_LOGW(TAG, "gallery %s: label cap %d hit — newest labels dropped",
                 date, GAL_MAX_LABELS);
    fclose(fp);
    t->n = count;
    return count;
}

/* GET /api/event?f=/captures/YYYY-MM-DD/NAME.jpg — every frame of the VISIT that
 * one frame belongs to, so a viewer can show the whole burst instead of a single
 * still (§3.4, v3.19).
 *
 * A motion event labels only its trigger frame in the visit log, so the log rows
 * ARE the event boundaries: a visit runs from its own first frame up to the next
 * logged first frame. That is derived here, ONCE, server-side, and both the live
 * view and the Gallery call it. The Gallery's 15 s GPGAP propagation is a DISPLAY
 * heuristic for badge text; deriving the frame list from that separately would let
 * the two quietly disagree about which frames make up the same visit.
 *
 * `f` may be ANY frame of the visit, not just the first — the live view passes
 * spFile, the event's peak-confidence frame, which is usually mid-burst. */
#define EV_MAX_FRAMES 48
/* Collector for the frame walk below: keeps the names falling inside [lo, hi). */
typedef struct { char (*names)[48]; int n; const char *lo; const char *hi; } ev_pick_t;
static void ev_pick_cb(const char *nm, void *ctx)
{
    ev_pick_t *p = (ev_pick_t *) ctx;
    if (nm[0] == '.' || !strstr(nm, ".jpg")) return;
    if (p->lo[0] && strcmp(nm, p->lo) < 0) return;
    if (p->hi[0] && strcmp(nm, p->hi) >= 0) return;
    if (p->n >= EV_MAX_FRAMES) return;
    strlcpy(p->names[p->n++], nm, 48);
}
#define EV_OBUF       4096  /* reply buffer; own constant - EVENTS_OBUF is declared below */    /* a burst is ~5-10; cap so one event can't flood the reply */
static esp_err_t h_event(httpd_req_t *req)
{
    char query[160] = {0}, f[128] = {0};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "f", f, sizeof(f));
    /* httpd_query_key_value does NOT percent-decode, and the caller builds
     * this with encodeURIComponent, so every "/" arrives as %2F. Without
     * this the "/captures/" check below fails on every real browser request
     * while a hand-typed curl with raw slashes works perfectly — which is
     * exactly how it shipped broken (v3.23). Same call every other handler
     * in this file already makes. */
    url_decode(f);
    httpd_resp_set_type(req, "application/json");

    /* Accept only "/captures/<date>/<name>" — this string reaches opendir(). */
    const char *pfx = "/captures/";
    if (strncmp(f, pfx, strlen(pfx)) != 0 || strstr(f, "..")) {
        httpd_resp_sendstr(req, "{\"files\":[]}");
        return ESP_OK;
    }
    char date[36] = {0}, base[48] = {0};
    const char *p = f + strlen(pfx);
    const char *slash = strchr(p, '/');
    if (!slash || (size_t)(slash - p) >= sizeof(date)) {
        httpd_resp_sendstr(req, "{\"files\":[]}");
        return ESP_OK;
    }
    memcpy(date, p, (size_t)(slash - p));
    strlcpy(base, slash + 1, sizeof(base));
    for (const char *c = date; *c; c++)
        if (!isalnum((unsigned char) *c) && *c != '-') {
            httpd_resp_sendstr(req, "{\"files\":[]}");
            return ESP_OK;
        }

    if (!storage_sd_present() || !date[0] || !base[0]) {
        httpd_resp_sendstr(req, "{\"files\":[]}");
        return ESP_OK;
    }

    gal_tab_t *tab = heap_caps_calloc(1, sizeof(gal_tab_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int nlabels = tab ? gal_build_labels(date, tab) : 0;

    /* Bracket the visit: `lo` = the latest event-start at or before this frame,
     * `hi` = the earliest one after it. Capture names are timestamp-ordered, so
     * lexicographic order IS chronological order and a plain strcmp suffices.
     * No label at or before the frame (lo empty) means the frame precedes every
     * logged event that day; the [lo, hi) window then starts at the day's first
     * file, which is the honest answer rather than an empty reply. */
    char lo[48] = "", hi[48] = "";
    int  lo_i = -1;
    for (int i = 0; i < nlabels; i++) {
        const char *b = tab->l[i].base;
        if (strcmp(b, base) <= 0) {
            if (!lo[0] || strcmp(b, lo) > 0) { strlcpy(lo, b, sizeof(lo)); lo_i = i; }
        } else {
            if (!hi[0] || strcmp(b, hi) < 0) strlcpy(hi, b, sizeof(hi));
        }
    }

    /* Collect the window's filenames, then sort — readdir order is arbitrary. */
    /* NOT static: two browsers can sit in this handler at once and a shared
     * buffer would interleave their frame lists. */
    char (*names)[48] = heap_caps_calloc(EV_MAX_FRAMES, 48,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Walks both layouts (v3.41). Names stay bare, so the [lo, hi) bracket and
     * the sort below are unchanged — the hour bucket is invisible here. */
    ev_pick_t pick = { names, 0, lo, hi };
    if (names) storage_capture_foreach(date, ev_pick_cb, &pick);
    int n = pick.n;
    for (int i = 1; i < n; i++) {                    /* insertion sort, n is tiny */
        char tmp[48];
        strlcpy(tmp, names[i], sizeof(tmp));
        int j = i - 1;
        while (j >= 0 && strcmp(names[j], tmp) > 0) { strlcpy(names[j + 1], names[j], 48); j--; }
        strlcpy(names[j + 1], tmp, 48);
    }

    char *obuf = malloc(EV_OBUF);
    if (!obuf) {
        free(tab); free(names);
        httpd_resp_sendstr(req, "{\"files\":[]}");
        return ESP_OK;
    }
    const char *sp = "";
    int pct = 0, state = 0;
    if (lo_i >= 0) {
        if (tab->l[lo_i].spi != GAL_SPI_NONE) sp = tab->sp[tab->l[lo_i].spi];
        pct   = tab->l[lo_i].pct;
        state = tab->l[lo_i].state;
    }
    char spe[96];
    json_escape(spe, sizeof(spe), sp);
    size_t used = 0;
    int w = snprintf(obuf, EV_OBUF,
                     "{\"date\":\"%.36s\",\"first\":\"%.47s\",\"sp\":\"%s\","
                     "\"pct\":%d,\"st\":%d,\"files\":[", date, lo, spe, pct, state);
    used = (size_t) json_fit(__func__, w, EV_OBUF);
    for (int i = 0; i < n; i++) {
        w = snprintf(obuf + used, EV_OBUF - used, "%s\"%.47s\"",
                     i ? "," : "", names[i]);
        used += (size_t) json_fit(__func__, w, EV_OBUF - used);
    }
    w = snprintf(obuf + used, EV_OBUF - used, "]}");
    used += (size_t) json_fit(__func__, w, EV_OBUF - used);

    httpd_resp_send(req, obuf, used);
    free(obuf); free(tab); free(names);
    return ESP_OK;
}

/* GET /api/events?date=YYYY-MM-DD — files of one capture day, each annotated
 * with its species label + confidence when it's a logged event's first frame */
#define EVENTS_OBUF 4096   /* response send-buffer; flush at this fill (v1.98) */
/* Streaming state for the gallery listing: one JSON item per capture, flushed
 * at ~EVENTS_OBUF so a 2600-image day goes out in a few dozen sends rather than
 * one chunk per file (v1.98). */
typedef struct {
    httpd_req_t *req;
    char        *obuf;
    size_t       used;
    bool         first;
    gal_tab_t   *tab;
    int          nlabels;
} ev_list_t;

static void ev_list_cb(const char *nm, void *ctx)
{
    ev_list_t *L = (ev_list_t *) ctx;
    if (nm[0] == '.') return;
    const char *sp = "", *pf = "";
    int pct = 0, state = 0, src = 0;
    bool confirmed = false, labelled = false;
    for (int i = 0; i < L->nlabels; i++)
        if (strcmp(L->tab->l[i].base, nm) == 0) {
            if (L->tab->l[i].spi != GAL_SPI_NONE) sp = L->tab->sp[L->tab->l[i].spi];
            if (L->tab->l[i].pfi != GAL_PF_NONE)  pf = L->tab->pf[L->tab->l[i].pfi];
            pct       = L->tab->l[i].pct;
            state     = L->tab->l[i].state;
            src       = L->tab->l[i].src;
            confirmed = gal_confirmed(L->tab->l[i].state);
            labelled  = true; break;
        }
    char item[480];   /* + the per-frame "pf" field (up to GAL_PF_LEN) */
    int len;
    if (labelled)
        len = snprintf(item, sizeof(item),
                       "%s{\"f\":\"%.48s\",\"sp\":\"%s\",\"pct\":%d,\"c\":%s,\"st\":%d,\"src\":%d,\"pf\":\"%s\"}",
                       L->first ? "" : ",", nm, sp, pct,
                       confirmed ? "true" : "false", state, src, pf);
    else
        len = snprintf(item, sizeof(item), "%s{\"f\":\"%.48s\",\"st\":0}",
                       L->first ? "" : ",", nm);
    if (len < 0) return;
    if (L->used + (size_t) len > EVENTS_OBUF) {   /* flush before overflow */
        httpd_resp_send_chunk(L->req, L->obuf, L->used);
        L->used = 0;
    }
    memcpy(L->obuf + L->used, item, len);
    L->used += len;
    L->first = false;
}
static esp_err_t h_events(httpd_req_t *req)
{
    char query[64] = {0}, date[36] = {0};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "date", date, sizeof(date));
    for (const char *c = date; *c; c++) {            /* dirname chars only */
        if (!isalnum((unsigned char) *c) && *c != '-') {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad date");
            return ESP_OK;
        }
    }

    httpd_resp_set_type(req, "application/json");
    char dir[112];
    (void) dir;
    if (!storage_sd_present() || !date[0]) {
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }

    gal_tab_t *tab = heap_caps_calloc(1, sizeof(gal_tab_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int nlabels = tab ? gal_build_labels(date, tab) : 0;

    /* Two things dominated this handler on a busy day (v1.98):
     *  - one httpd_resp_send_chunk() PER FILE — on a 2000+ image day that's 2400
     *    tiny chunked TCP writes, and the per-write overhead (not the SD, not the
     *    CPU match) was most of the ~11 s. Buffer items and flush at ~4 KB so the
     *    whole day goes out in a few dozen sends.
     *  - a per-file stat() for byte size, feeding only a cosmetic "· NN KB" tile
     *    label nobody reads — dropped (removes an SD metadata read per file).
     * A ~1-2 s floor remains: gal_build_labels reads the whole month's visit-log
     * CSV each call (unavoidable with one monthly file — a per-day log would fix
     * it, but that's a larger change touching stats/export). */
    char *obuf = malloc(EVENTS_OBUF);
    if (!obuf) {
        free(tab);
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }
    /* Walks both layouts (v3.41); `f` stays the bare filename, so the UI keeps
     * building /captures/<date>/<f> and nothing downstream sees the bucket. */
    ev_list_t L = { req, obuf, 0, true, tab, nlabels };
    L.obuf[L.used++] = '[';
    storage_capture_foreach(date, ev_list_cb, &L);
    if (L.used + 1 > EVENTS_OBUF) { httpd_resp_send_chunk(req, obuf, L.used); L.used = 0; }
    obuf[L.used++] = ']';
    httpd_resp_send_chunk(req, obuf, L.used);
    httpd_resp_send_chunk(req, NULL, 0);
    free(tab);
    free(obuf);
    return ESP_OK;
}

/* GET /api/labels — species vocabulary for the relabel picker (§3.4/v1.51):
 * the model's Northern-European subset, each as raw common/latin (the values
 * stored on relabel) plus a display name localized to the current language. */
static esp_err_t h_labels(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "[", 1);
    int n = classify_label_count();
    bool first = true;
    for (int i = 0; i < n; i++) {
        if (!classify_label_region(i)) continue;
        const char *raw = classify_label(i);
        const char *open = strrchr(raw, '(');
        if (!open) continue;                     /* guard classes (background) */
        char latin[64], common[64];
        size_t ll = (size_t) (open - raw);
        while (ll > 0 && raw[ll-1] == ' ') ll--;
        if (ll >= sizeof(latin)) ll = sizeof(latin) - 1;
        memcpy(latin, raw, ll); latin[ll] = '\0';
        const char *cp = strchr(open, ')');
        size_t cl = cp ? (size_t) (cp - (open + 1)) : strlen(open + 1);
        if (cl >= sizeof(common)) cl = sizeof(common) - 1;
        memcpy(common, open + 1, cl); common[cl] = '\0';
        char disp[96];
        species_localize(common, latin, g_settings.lang, disp, sizeof(disp));
        char c_e[80], l_e[80], d_e[112];
        json_escape(c_e, sizeof(c_e), common);
        json_escape(l_e, sizeof(l_e), latin);
        json_escape(d_e, sizeof(d_e), disp);
        char item[300];
        int len = snprintf(item, sizeof(item), "%s{\"c\":\"%s\",\"l\":\"%s\",\"d\":\"%s\"}",
                           first ? "" : ",", c_e, l_e, d_e);
        httpd_resp_send_chunk(req, item, len);
        first = false;
    }
    /* Off-model target species (§3.2.1/§3.2.2): the operator's curated target
     * list (Artsliste.txt) — offered in the relabel picker whether or not the
     * current model can emit them, so every target species is a one-click
     * ground-truth pick. Shared with the Claude fallback + iNat mask via
     * target_species.c so the three never diverge. Any entry already emitted
     * above as a model class is skipped so it appears once (dedup keyed on the
     * Latin binomial — e.g. Lavskrike, now a real class in nordic). Norwegian
     * names live in species_i18n.c. */
    for (size_t e = 0; e < TARGET_SPECIES_N; e++) {
        /* Skip if the model already emitted this Latin binomial as a class. */
        bool dup = false;
        for (int i = 0; i < n && !dup; i++) {
            if (!classify_label_region(i)) continue;
            const char *raw = classify_label(i);
            const char *op = strrchr(raw, '(');
            if (!op) continue;
            size_t rl = (size_t) (op - raw);
            while (rl > 0 && raw[rl-1] == ' ') rl--;
            if (rl == strlen(TARGET_SPECIES[e].latin) &&
                strncmp(raw, TARGET_SPECIES[e].latin, rl) == 0) dup = true;
        }
        if (dup) continue;
        char disp[96];
        species_localize(TARGET_SPECIES[e].common, TARGET_SPECIES[e].latin,
                         g_settings.lang, disp, sizeof(disp));
        char c_e[80], l_e[80], d_e[112];
        json_escape(c_e, sizeof(c_e), TARGET_SPECIES[e].common);
        json_escape(l_e, sizeof(l_e), TARGET_SPECIES[e].latin);
        json_escape(d_e, sizeof(d_e), disp);
        char item[300];
        int len = snprintf(item, sizeof(item), "%s{\"c\":\"%s\",\"l\":\"%s\",\"d\":\"%s\"}",
                           first ? "" : ",", c_e, l_e, d_e);
        httpd_resp_send_chunk(req, item, len);
        first = false;
    }
    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* GET /api/labels/confirmed — every human-verified row across all monthly
 * visit logs, as ground-truth training labels for the §3.2.1 Nordic retrain
 * (v1.57). A row counts as confirmed when its "corrected" column is non-empty
 * (written only by the v1.51 relabel path). Emits the raw stored common name
 * and Latin binomial (language-independent, unlike /api/events' localized
 * label) plus the capture path so the export tool can pull the image:
 *   [{"f":"/captures/DATE/NAME.jpg","c":"Dompap","l":"Pyrrhula pyrrhula",
 *     "ts":"2026-07-10T21:30:08"}, ...]
 * Streamed chunked — the set grows unbounded as the user keeps relabeling. */
static esp_err_t h_labels_confirmed(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "[", 1);
    bool first = true;
    DIR *d = storage_sd_present() ? opendir(STORAGE_MOUNT_POINT "/log") : NULL;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_type != DT_REG) continue;
            if (strncmp(e->d_name, "visits-", 7) != 0 || !strstr(e->d_name, ".csv"))
                continue;
            char path[64];
            snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/log/%.40s", e->d_name);
            FILE *fp = fopen(path, "r");
            if (!fp) continue;
            char line[768];
            bool header = true;
            while (fgets(line, sizeof(line), fp)) {
                if (header) { header = false; continue; }
                if (line[0] == '\0' || line[0] == '\n') continue;
                char *p = line;
                char *ts        = csv_next_field(&p);
                csv_next_field(&p);                    /* species (model guess) */
                csv_next_field(&p);                    /* confidence */
                csv_next_field(&p);                    /* frames */
                char *first_fr  = csv_next_field(&p);
                char *corrected = csv_next_field(&p);
                char *latin     = csv_next_field(&p);
                char *roi       = csv_next_field(&p);   /* "x0-y0-x1-y1" or empty (whole frame) */
                if (!corrected[0] || !first_fr[0]) continue;   /* confirmed rows only */
                char f_e[112], c_e[80], l_e[80], t_e[40], r_e[48];
                json_escape(f_e, sizeof(f_e), first_fr);
                json_escape(c_e, sizeof(c_e), corrected);
                json_escape(l_e, sizeof(l_e), latin);
                json_escape(t_e, sizeof(t_e), ts);
                json_escape(r_e, sizeof(r_e), roi);
                char item[400];
                int len = snprintf(item, sizeof(item),
                    "%s{\"f\":\"%s\",\"c\":\"%s\",\"l\":\"%s\",\"ts\":\"%s\",\"roi\":\"%s\"}",
                    first ? "" : ",", f_e, c_e, l_e, t_e, r_e);
                httpd_resp_send_chunk(req, item, len);
                first = false;
            }
            fclose(fp);
        }
        closedir(d);
    }
    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* POST /api/relabel (date, f, c[, l]) — set the user-confirmed species on an
 * image's visit row (§3.4/v1.51). `c` is the common name (stored in the
 * "corrected" column), `l` its binomial (stored in "latin"); free-text `c`
 * with empty `l` is allowed. Adds a row if the image has none. */
static esp_err_t h_relabel(httpd_req_t *req)
{
    char body[256] = {0};
    int rlen = MIN(req->content_len, (int) sizeof(body) - 1);
    int got = 0;
    while (got < rlen) {
        int r = httpd_req_recv(req, body + got, rlen - got);
        if (r <= 0) break;
        got += r;
    }
    char date[16] = {0}, file[80] = {0}, common[80] = {0}, latin[80] = {0};
    httpd_query_key_value(body, "date", date, sizeof(date));
    httpd_query_key_value(body, "f",    file, sizeof(file));
    httpd_query_key_value(body, "c",    common, sizeof(common));
    httpd_query_key_value(body, "l",    latin, sizeof(latin));
    url_decode(date); url_decode(file); url_decode(common); url_decode(latin);

    httpd_resp_set_type(req, "application/json");
    if (strlen(date) != 10 || !file[0] || !common[0] ||
        strstr(file, "..") || strchr(file, '/') || strchr(file, '\\')) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad params");
        return ESP_OK;
    }
    if (storage_relabel(date, file, common, latin) != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"relabel failed\"}");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "relabel %s/%s -> %s", date, file, common);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* POST /api/relabel-batch (date, c[, l], files=a.jpg,b.jpg,...) — set one species
 * on many images in a SINGLE monthly-CSV rewrite (§3.4/v1.98). The Gallery's bulk
 * "Set species" used to fire one /api/relabel per image, and since each of those
 * rewrites the whole month's CSV, a 40-image op was 40 full rewrites serialized
 * through the single httpd task — slow and UI-blocking. This does it in one pass.
 * The body is read in full (the file list spans several TCP segments), same as
 * the batch-delete handler. */
static esp_err_t h_relabel_batch(httpd_req_t *req)
{
    int cap = MIN(req->content_len, 16384);
    char *body = calloc(1, cap + 1);
    if (!body) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    int got = 0;
    while (got < cap) {
        int r = httpd_req_recv(req, body + got, cap - got);
        if (r <= 0) break;
        got += r;
    }
    if (got <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_OK; }
    body[got] = '\0';

    char date[16] = {0}, common[80] = {0}, latin[80] = {0};
    httpd_query_key_value(body, "date", date, sizeof(date));
    httpd_query_key_value(body, "c",    common, sizeof(common));
    httpd_query_key_value(body, "l",    latin,  sizeof(latin));
    url_decode(date); url_decode(common); url_decode(latin);

    httpd_resp_set_type(req, "application/json");
    if (strlen(date) != 10 || !common[0]) {
        free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad params"); return ESP_OK;
    }

    /* files=a.jpg,b.jpg,... parsed straight from the body (not a fixed field
     * buffer) so a long selection isn't truncated. Filenames are safe chars, so
     * no url-decode; reject any that could escape the day dir. Pointers index
     * into body, valid until it's freed below — after storage_relabel_batch. */
    char *fl = strstr(body, "files=");
    if (!fl) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no files"); return ESP_OK; }
    fl += 6;
    char *amp = strchr(fl, '&');
    if (amp) *amp = '\0';
    int nmax = 1;
    for (char *q = fl; *q; q++) if (*q == ',') nmax++;
    const char **names = malloc(nmax * sizeof(char *));
    if (!names) { free(body); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    int n = 0;
    for (char *tok = fl; tok && *tok; ) {
        char *comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        if (tok[0] && !strchr(tok, '/') && !strstr(tok, "..") && !strchr(tok, '\\'))
            names[n++] = tok;
        if (!comma) break;
        tok = comma + 1;
    }
    if (n == 0) { free(names); free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no valid files"); return ESP_OK; }

    int applied = 0;
    esp_err_t err = storage_relabel_batch(date, names, n, common, latin, &applied);
    free(names);
    free(body);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"relabel failed\"}");
        return ESP_OK;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"applied\":%d,\"requested\":%d}", applied, n);
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* POST /api/confirm (date, f) — accept the model's existing classification as
 * the human-confirmed label (§3.4/v1.59), without re-running the model or
 * retyping the species. One-click "yes, the ESP32 got it right." Copies the
 * row's species into corrected; a row with nothing to confirm (no real species,
 * or already confirmed) replies ok:false so the UI can leave the badge as-is. */
static esp_err_t h_confirm(httpd_req_t *req)
{
    char body[160] = {0};
    int rlen = MIN(req->content_len, (int) sizeof(body) - 1);
    int got = 0;
    while (got < rlen) {
        int r = httpd_req_recv(req, body + got, rlen - got);
        if (r <= 0) break;
        got += r;
    }
    char date[16] = {0}, file[80] = {0};
    httpd_query_key_value(body, "date", date, sizeof(date));
    httpd_query_key_value(body, "f",    file, sizeof(file));
    url_decode(date); url_decode(file);

    httpd_resp_set_type(req, "application/json");
    if (strlen(date) != 10 || !file[0] ||
        strstr(file, "..") || strchr(file, '/') || strchr(file, '\\')) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad params");
        return ESP_OK;
    }
    esp_err_t e = storage_confirm(date, file);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "confirm %s/%s", date, file);
        httpd_resp_sendstr(req, "{\"ok\":true}");
    } else if (e == ESP_ERR_NOT_FOUND) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"nothing to confirm\"}");
    } else {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"confirm failed\"}");
    }
    return ESP_OK;
}

/* DELETE /captures/... — remove one stored capture (Gallery tab) */
static esp_err_t h_captures_delete(httpd_req_t *req)
{
    if (!storage_sd_present() || strstr(req->uri, "..") || strlen(req->uri) > 120) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_OK;
    }
    /* Logical URI → either layout (v3.41). */
    char path[192], day[40], name[64];
    int rc = -1;
    if (storage_capture_split(req->uri, day, sizeof(day), name, sizeof(name))) {
        rc = storage_capture_unlink(day, name);
    } else {
        snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "%.120s", req->uri);
        rc = unlink(path);
        if (rc == 0) storage_capture_counts_invalidate(NULL);   /* day unknown here */
    }
    if (rc != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "deleted %s", req->uri);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/* Defined further down with the settings handlers; used here for the batch
 * delete body. */
static void form_field(const char *body, const char *key, char *out, size_t olen);

/* POST /api/captures/delete — Gallery bulk cleanup (§3.4). Body (urlencoded):
 * date=YYYY-MM-DD and either all=1 (delete the whole day-folder) or
 * files=a.jpg,b.jpg,... (delete just those). Photos only, unless stats=1 is
 * also set (the "wipe day" action), which additionally removes that day's
 * visit-log rows. */
static esp_err_t h_captures_delete_batch(httpd_req_t *req)
{
    int cap = MIN(req->content_len, 16384);
    char *body = calloc(1, cap + 1);
    if (!body) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    /* Read the whole body, not just the first TCP segment: a large multi-
     * select list (files=a.jpg,b.jpg,...) easily spans several packets, and a
     * single httpd_req_recv() would truncate it — silently deleting only the
     * files that fit in the first ~1.4 KB. Loop like every other batch handler. */
    int got = 0;
    while (got < cap) {
        int r = httpd_req_recv(req, body + got, cap - got);
        if (r <= 0) break;
        got += r;
    }
    if (got <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_OK; }
    body[got] = '\0';

    char date[36] = {0}, all[4] = {0}, stats[4] = {0};
    form_field(body, "date=", date, sizeof(date));
    form_field(body, "all=",  all,  sizeof(all));
    form_field(body, "stats=", stats, sizeof(stats));
    bool bad = !date[0] || strstr(date, "..");
    for (const char *c = date; *c && !bad; c++)
        if (!isalnum((unsigned char) *c) && *c != '-') bad = true;
    if (bad) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad date"); return ESP_OK; }

    char dir[112];
    snprintf(dir, sizeof(dir), STORAGE_MOUNT_POINT "/captures/%.36s", date);
    int deleted = 0;

    storage_write_lock();
    if (all[0] == '1') {
        /* Removes both layouts and the hour folders with it (v3.41). */
        deleted = storage_capture_foreach(date, gal_count_cb, NULL);
        storage_capture_remove_day(date);
    } else {
        /* files=a.jpg,b.jpg,... — parsed straight from the body so a long
         * multi-select list isn't truncated by a fixed field buffer. */
        char *fl = strstr(body, "files=");
        char *end = fl ? strchr(fl, '&') : NULL;
        for (char *tok = fl ? fl + 6 : NULL; tok && *tok && (!end || tok < end); ) {
            char *comma = strchr(tok, ',');
            char *stop = comma;
            if (end && (!stop || stop > end)) stop = end;
            size_t tl = stop ? (size_t) (stop - tok) : strlen(tok);
            char fname[52];
            if (tl > 0 && tl < sizeof(fname)) {
                memcpy(fname, tok, tl);
                fname[tl] = '\0';
                if (!strchr(fname, '/') && !strstr(fname, "..")) {
                    if (storage_capture_unlink(date, fname) == 0) deleted++;
                }
            }
            if (!comma || (end && comma >= end)) break;
            tok = comma + 1;
        }
    }
    storage_write_unlock();

    int stats_removed = 0;
    if (stats[0] == '1') stats_removed = storage_reset_stats_day(date);
    free(body);

    ESP_LOGI(TAG, "gallery delete: %d file(s), %d stat row(s) from %s",
             deleted, stats_removed, date);
    char resp[72];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"deleted\":%d,\"statsRemoved\":%d}",
             deleted, stats_removed);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* ── Stats endpoints (FSD §3.4, §6) — aggregated from the visit logs ────── */
/* Strict "YYYY-MM-DD" shape check (v2.69). The date feeds
 * storage_visit_log_path and thence a filename — anything less strict would
 * let a crafted query name an arbitrary /sd/log file. */
static bool stats_date_valid(const char *d)
{
    if (strlen(d) != 10 || d[4] != '-' || d[7] != '-') return false;
    for (int i = 0; i < 10; i++)
        if (i != 4 && i != 7 && (d[i] < '0' || d[i] > '9')) return false;
    return true;
}

/* Resolve the Stats scope: ?scope=day&date=YYYY-MM-DD → that day (v2.69 date
 * picker); ?scope=day alone → today's "YYYY-MM-DD" (v2.07 Today view);
 * anything else → "" (all-time). Guards the pre-SNTP ~1970 clock: if the
 * clock isn't synced (and no explicit date given), returns "" (all-time)
 * rather than a bogus 1970 day. The empty string is what
 * stats_collect_scoped treats as all-time. */
static const char *stats_scope_date(httpd_req_t *req, char *buf, size_t sz)
{
    buf[0] = '\0';
    char q[64] = {0}, scope[8] = {0}, date[16] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "scope", scope, sizeof(scope));
        httpd_query_key_value(q, "date", date, sizeof(date));
    }
    if (strcmp(scope, "day") != 0) return buf;
    if (stats_date_valid(date)) { strlcpy(buf, date, sz); return buf; }
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year + 1900 >= 2020)
        strftime(buf, sz, "%Y-%m-%d", &tmv);
    return buf;
}

static esp_err_t h_stats_daily(httpd_req_t *req)
{
    stats_t *st = calloc(1, sizeof(stats_t));
    if (!st) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    char scope[12];
    stats_collect_scoped(st, stats_scope_date(req, scope, sizeof(scope)));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "[", 1);
    for (int i = 0; i < st->day_count; i++) {
        char item[64];
        int len = snprintf(item, sizeof(item), "%s{\"d\":\"%s\",\"n\":%u}",
                           i ? "," : "", st->day[i], st->day_n[i]);
        httpd_resp_send_chunk(req, item, len);
    }
    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    free(st);
    return ESP_OK;
}

static esp_err_t h_stats_species(httpd_req_t *req)
{
    stats_t *st = calloc(1, sizeof(stats_t));
    if (!st) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    char scope[12];
    stats_collect_scoped(st, stats_scope_date(req, scope, sizeof(scope)));
    httpd_resp_set_type(req, "application/json");
    /* Object, not a bare array (v1.46): confirmed false positives ("no bird"
     * rows, §3.4) ride alongside the species rows instead of polluting them. */
    char head[96], since_e[28];
    json_escape(since_e, sizeof(since_e), g_settings.stats_reset_ts);
    int hl = snprintf(head, sizeof(head), "{\"falsePos\":%lu,\"since\":\"%s\",\"rows\":[",
                      (unsigned long) st->false_pos, since_e);
    httpd_resp_send_chunk(req, head, hl);
    for (int i = 0; i < st->sp_count; i++) {
        char species[80];
        species_localize(st->sp[i], st->sp_latin[i], g_settings.lang,
                          species, sizeof(species));
        /* "s" is the localized display name; "key" is what the images endpoint
         * matches rows on: the Latin binomial when the row has one (v2.70 — a
         * merged row spans several raw common names), else the raw log value. */
        char s_esc[96], k_esc[80];
        json_escape(s_esc, sizeof(s_esc), species);
        json_escape(k_esc, sizeof(k_esc),
                    st->sp_latin[i][0] ? st->sp_latin[i] : st->sp[i]);
        char item[256];
        int len = snprintf(item, sizeof(item),
                           "%s{\"s\":\"%s\",\"key\":\"%s\",\"n\":%u,\"first\":\"%s\",\"last\":\"%s\"}",
                           i ? "," : "", s_esc, k_esc, st->sp_n[i],
                           st->sp_first[i], st->sp_last[i]);
        httpd_resp_send_chunk(req, item, len);
    }
    /* Confirmed false positives as their own row (§3.4/v1.50): count +
     * first/last, keyed on the raw "no bird" species so its images list too. */
    if (st->false_pos > 0) {
        char fp[80];
        species_localize("no bird", "", g_settings.lang, fp, sizeof(fp));
        char fp_esc[96];
        json_escape(fp_esc, sizeof(fp_esc), fp);
        char item[224];
        int len = snprintf(item, sizeof(item),
            "%s{\"s\":\"%s\",\"key\":\"no bird\",\"fp\":true,\"n\":%lu,\"first\":\"%s\",\"last\":\"%s\"}",
            st->sp_count ? "," : "", fp_esc, (unsigned long) st->false_pos,
            st->fp_first, st->fp_last);
        httpd_resp_send_chunk(req, item, len);
    }
    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    free(st);
    return ESP_OK;
}

/* GET /api/stats/images?sp=<raw species>&limit=N (N<=10)[&scope=day] — the
 * last N first_frame images for a species/false-positive row (FSD §3.4/v1.50).
 * scope=day (v2.68) restricts to today's log so the Today view's row click
 * shows today's images only. Scope is parsed from the local query buffer, not
 * stats_scope_date(): that helper re-reads the query into its own 48-byte
 * buffer, which an encoded sp= can overflow — truncation would silently drop
 * the scope and quietly serve all-time again. Same pre-SNTP ~1970 clock guard. */
static esp_err_t h_stats_images(httpd_req_t *req)
{
    char query[200] = {0}, sp[80] = {0}, lim[8] = {0}, scope[8] = {0},
         dateq[16] = {0};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "sp", sp, sizeof(sp));
    httpd_query_key_value(query, "limit", lim, sizeof(lim));
    httpd_query_key_value(query, "scope", scope, sizeof(scope));
    httpd_query_key_value(query, "date", dateq, sizeof(dateq));
    url_decode(sp);
    if (!sp[0]) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing sp"); return ESP_OK; }
    int max = lim[0] ? atoi(lim) : 10;
    if (max < 1) max = 1;
    if (max > 10) max = 10;
    char day[12] = "";
    if (stats_date_valid(dateq)) {          /* explicit day (v2.69 date picker) */
        strlcpy(day, dateq, sizeof(day));
    } else if (strcmp(scope, "day") == 0) { /* "Today", with the ~1970 guard */
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        if (tmv.tm_year + 1900 >= 2020)
            strftime(day, sizeof(day), "%Y-%m-%d", &tmv);
    }

    stats_img_t *imgs = calloc(max, sizeof(stats_img_t));
    if (!imgs) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    int n = stats_list_images(sp, day, imgs, max);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "[", 1);
    for (int i = 0; i < n; i++) {
        char f_esc[96];
        json_escape(f_esc, sizeof(f_esc), imgs[i].path);
        char item[160];
        int len = snprintf(item, sizeof(item), "%s{\"f\":\"%s\",\"t\":\"%s\"}",
                           i ? "," : "", f_esc, imgs[i].ts);
        httpd_resp_send_chunk(req, item, len);
    }
    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    free(imgs);
    return ESP_OK;
}

static esp_err_t h_stats_hourly(httpd_req_t *req)
{
    stats_t *st = calloc(1, sizeof(stats_t));
    if (!st) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    char scope[12];
    stats_collect_scoped(st, stats_scope_date(req, scope, sizeof(scope)));
    char buf[192] = "[";
    for (int h = 0; h < 24; h++) {
        char n[10];
        snprintf(n, sizeof(n), "%s%u", h ? "," : "", st->hour[h]);
        strlcat(buf, n, sizeof(buf));
    }
    strlcat(buf, "]", sizeof(buf));
    free(st);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* POST /api/recheck (date=YYYY-MM-DD[&files=a.jpg,b.jpg,...]) — re-run
 * species ID over that day's visit-log rows with the current model/settings
 * (FSD §3.4); `files` narrows it to the rows whose first frame is in the
 * list (Gallery recheck-selected). Asynchronous; GET reports progress.
 * Body is heap-read like captures/delete: a large multi-select list would
 * overflow any sensible stack buffer. */
#define RECHECK_MAX_BODY (8 * 1024)
static esp_err_t h_recheck_post(httpd_req_t *req)
{
    int total = MIN(req->content_len, RECHECK_MAX_BODY);
    char *body = calloc(1, total + 1);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }
    int got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, body + got, total - got);
        if (r <= 0) break;
        got += r;
    }
    char *dp = strstr(body, "date=");
    char date[16] = {0};
    if (dp) strlcpy(date, dp + 5, sizeof(date));
    char *amp = strchr(date, '&');
    if (amp) *amp = '\0';
    char *files = strstr(body, "files=");
    if (files) {
        files += 6;
        char *end = strchr(files, '&');
        if (end) *end = '\0';
    }
    if (strlen(date) != 10 || date[4] != '-' || date[7] != '-') {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad date");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    if (!classify_available()) {
        free(body);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"error\":\"no classifier (no model on SD?)\"}");
        return ESP_OK;
    }
    bool started = classify_recheck_start(date, files);
    free(body);
    if (!started) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"error\":\"a recheck is already running\"}");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "recheck started for %s%s", date, files ? " (selected files)" : "");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t h_recheck_get(httpd_req_t *req)
{
    bool busy;
    int done, total;
    char date[16];
    classify_recheck_status(&busy, &done, &total, date, sizeof(date));
    char buf[96];
    snprintf(buf, sizeof(buf),
             "{\"busy\":%s,\"date\":\"%s\",\"done\":%d,\"total\":%d}",
             busy ? "true" : "false", date, done, total);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* POST /api/stats/reset — start a fresh statistics window (FSD §3.4). NON-
 * DESTRUCTIVE (v2.02): records `now` as the stats-reset epoch, so stats count
 * only visits at/after it. The visit-log CSVs are NOT deleted, so every
 * confirmed label + ROI (the gallery and the retrain export) survives a reset —
 * statistics are decoupled from the ground-truth data. Requires an NTP-synced
 * clock; otherwise `now` is ~1970 and the epoch would filter nothing. */
static esp_err_t h_stats_reset(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 < 2020) {
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"error\":\"clock not synced yet \\u2014 wait for NTP time, then reset\"}");
        return ESP_OK;
    }
    strftime(g_settings.stats_reset_ts, sizeof(g_settings.stats_reset_ts),
             "%Y-%m-%dT%H:%M:%S", &tm);
    settings_save();
    ESP_LOGI(TAG, "stats reset epoch set to %s (log preserved)", g_settings.stats_reset_ts);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"since\":\"%s\"}", g_settings.stats_reset_ts);
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* ── IP configuration endpoints (FSD §4.5, RemoteStart v1.37/38) ────────── */
static esp_err_t h_ipcfg_get(httpd_req_t *req)
{
    char live_ip[16] = "", live_mask[16] = "", live_gw[16] = "";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK) {
        snprintf(live_ip,   sizeof(live_ip),   IPSTR, IP2STR(&info.ip));
        snprintf(live_mask, sizeof(live_mask), IPSTR, IP2STR(&info.netmask));
        snprintf(live_gw,   sizeof(live_gw),   IPSTR, IP2STR(&info.gw));
    }
    char buf[320];
    snprintf(buf, sizeof(buf),
        "{\"static\":%s,\"ip\":\"%s\",\"mask\":\"%s\",\"gw\":\"%s\",\"dns\":\"%s\","
        "\"liveIp\":\"%s\",\"liveMask\":\"%s\",\"liveGw\":\"%s\"}",
        g_ipcfg_static ? "true" : "false",
        g_ipcfg_ip, g_ipcfg_mask, g_ipcfg_gw, g_ipcfg_dns,
        live_ip, live_mask, live_gw);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* Extracts one form field (key must include the '='), URL-decoded */
static void form_field(const char *body, const char *key, char *out, size_t olen)
{
    out[0] = '\0';
    const char *p = body;
    while ((p = strstr(p, key)) != NULL) {
        if (p == body || p[-1] == '&') break;
        p++;
    }
    if (!p) return;
    p += strlen(key);
    const char *end = strchr(p, '&');
    size_t l = end ? (size_t) (end - p) : strlen(p);
    if (l >= olen) l = olen - 1;
    memcpy(out, p, l);
    out[l] = '\0';
    url_decode(out);
}

/* Whether `key` (e.g. "gmdl=") appears as a real field in the body — i.e.
 * form_field would read it — distinguishing an ABSENT field from one that is
 * present but empty. Needed for fields where "" is a legal value (an empty
 * gmdl means "use the built-in default model id"), so a partial POST that
 * omits the field keeps the current value instead of blanking it. */
static bool has_field(const char *body, const char *key)
{
    const char *p = body;
    while ((p = strstr(p, key)) != NULL) {
        if (p == body || p[-1] == '&') return true;
        p++;
    }
    return false;
}

static esp_err_t h_ipcfg_save(httpd_req_t *req)
{
    char body[320] = {0};
    int  len = MIN(req->content_len, (int) sizeof(body) - 1);
    httpd_req_recv(req, body, len);

    char mode[12], ip[16], mask[16], gw[16], dns[16];
    form_field(body, "mode=", mode, sizeof(mode));
    form_field(body, "ip=",   ip,   sizeof(ip));
    form_field(body, "mask=", mask, sizeof(mask));
    form_field(body, "gw=",   gw,   sizeof(gw));
    form_field(body, "dns=",  dns,  sizeof(dns));

    bool is_static = (strcmp(mode, "static") == 0);
    if (is_static) {
        /* Server-side IPv4 validation (RemoteStart v1.37): a syntactically
         * bad static IP would still associate to the AP but be unreachable
         * over IP — indistinguishable from a hang. */
        esp_ip4_addr_t a;
        if (esp_netif_str_to_ip4(ip, &a) != ESP_OK ||
            esp_netif_str_to_ip4(mask, &a) != ESP_OK ||
            (gw[0]  && esp_netif_str_to_ip4(gw,  &a) != ESP_OK) ||
            (dns[0] && esp_netif_str_to_ip4(dns, &a) != ESP_OK)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid IPv4 address");
            return ESP_OK;
        }
    }

    g_ipcfg_static = is_static;
    strlcpy(g_ipcfg_ip,   ip,   sizeof(g_ipcfg_ip));
    strlcpy(g_ipcfg_mask, mask, sizeof(g_ipcfg_mask));
    strlcpy(g_ipcfg_gw,   gw,   sizeof(g_ipcfg_gw));
    strlcpy(g_ipcfg_dns,  dns,  sizeof(g_ipcfg_dns));

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><html><body style='font-family:Arial;background:#16281c;color:#eee;"
        "display:flex;justify-content:center;align-items:center;min-height:100vh'>"
        "<div style='text-align:center'><h2 style='color:#7fc98b'>Saved!</h2>"
        "<p>Applying IP configuration and rebooting…</p></div></body></html>");

    g_ipcfg_save_requested = true;
    return ESP_OK;
}

/* ── Settings endpoints (FSD §5) ────────────────────────────────────────── */
static esp_err_t h_settings_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    /* 8x8 detection zone as a 64-char '1'/'0' string (bit c = row c/8, col c%8,
     * row 0 top) — avoids sending a 64-bit mask through JS Number precision. */
    char zone[65];
    for (int c = 0; c < 64; c++)
        zone[c] = (g_settings.detect_zone >> c) & 1ULL ? '1' : '0';
    zone[64] = '\0';
    char buf[1400];  /* truncation here would emit malformed JSON and take the
                        whole Settings tab down — keep headroom (v1.96 added
                        resActive/resActiveStr, ~45 B; inat fields ~28 B; v2.81
                        added the sharpness/denoise/focus values plus the cam
                        capability block, ~190 B; v3.03 added the five System
                        Monitoring fields, up to ~150 B with a 64-char broker
                        host and a 48-char username) */
    const camera_caps_t *cc = camera_caps();
    /* ckey_set, never the key itself: this reply is world-readable on the LAN,
     * and the same posture as /api/wificfg (which reports configured SSIDs but
     * never the passwords). */
    int n = snprintf(buf, sizeof(buf),
        "{\"mode\":%d,\"sens\":%u,\"ccnt\":%u,\"civl\":%u,\"cool\":%u,"
        "\"conf\":%u,\"cap\":%u,\"qual\":%u,\"ir\":%u,\"rot\":%u,"
        "\"mirh\":%u,\"mirv\":%u,\"rfilt\":%u,"
        "\"res\":%u,\"resActive\":%d,\"resActiveStr\":\"%s\","
        "\"contrast\":%d,\"ae_level\":%d,"
        "\"sharpness\":%d,\"denoise\":%u,\"focus_mode\":%u,\"focus_pos\":%u,"
        /* Detected-sensor capabilities. One firmware serves every supported
         * camera, so the Settings tab can only know which controls are real by
         * asking the box what it found (v2.81). camAFBuild is the compile-time
         * answer and camAF the runtime one — they differ because AF can only be
         * confirmed by loading its firmware, which only happens once the
         * operator opts in. */
        "\"camName\":\"%s\",\"camMaxRes\":%d,\"camMaxResStr\":\"%s\","
        "\"camSharp\":%s,\"camDenoise\":%s,\"camAF\":%s,\"camAFBuild\":%s,"
        "\"tz\":\"%s\","
        "\"ntp\":\"%s\",\"lang\":%u,"
        "\"zone\":\"%s\",\"dzoom\":%u,\"mount\":%u,\"fshut\":%u,\"tta\":%u,\"qtn\":%u,"
        "\"cprov\":%u,\"ckey_set\":%s,\"gkey_set\":%s,\"gmodel\":\"%s\","
        "\"inatcv\":%u,\"ikey_set\":%s,\"isess_set\":%s,"
        "\"iuser\":\"%s\",\"ipass_set\":%s,\"loc\":\"%s\","
        /* System Monitoring (§13). hapass_set, never the password — same posture
         * as every other secret in this reply. */
        "\"haen\":%u,\"hahost\":\"%s\",\"haname\":\"%s\",\"haport\":%u,\"haiv\":%u,\"hauser\":\"%s\","
        "\"hapass_set\":%s,"
        /* Night sleep (§14). */
        "\"night\":%u,\"nprobe\":%u}",
        g_settings.mode, g_settings.motion_sensitivity, g_settings.capture_count,
        g_settings.capture_interval_ms, g_settings.cooldown_s,
        g_settings.confidence_pct, g_settings.sd_cap_pct,
        g_settings.stream_quality, g_settings.ir_led_mode, (unsigned) g_settings.rot_deg,
        (unsigned) g_settings.mirror_h, (unsigned) g_settings.mirror_v,
        (unsigned) g_settings.region_filter,
        /* res = the standing request (what's in NVS); resActive = what the
         * camera actually came up at. They differ after a degraded boot, or
         * after a res change that hasn't been rebooted into yet — the Settings
         * tab says so rather than letting the request quietly read as fact. */
        (unsigned) g_settings.resolution,
        camera_active_res() == CAMERA_RES_NONE ? -1 : (int) camera_active_res(),
        camera_framesize_str(),
        (int) g_settings.contrast,
        (int) g_settings.ae_level,
        (int) g_settings.sharpness, (unsigned) g_settings.denoise,
        (unsigned) g_settings.focus_mode, (unsigned) g_settings.focus_pos,
        cc->name,
        cc->max_res == CAMERA_RES_NONE ? -1 : (int) cc->max_res,
        cc->max_res == CAMERA_RES_NONE ? "" : camera_res_str(cc->max_res),
        cc->sharpness ? "true" : "false",
        cc->denoise   ? "true" : "false",
        cc->autofocus ? "true" : "false",
#if CONFIG_CAMERA_AF_SUPPORT
        "true",
#else
        "false",
#endif
        g_settings.timezone, g_settings.ntp_server,
        (unsigned) g_settings.lang, zone, (unsigned) g_settings.detect_zoom,
        (unsigned) g_settings.mount,
        (unsigned) g_settings.fast_shutter, (unsigned) g_settings.tta,
        (unsigned) g_settings.detect_quarantine_s,
        (unsigned) g_settings.cloud_provider,
        g_settings.claude_key[0] ? "true" : "false",
        g_settings.gemini_key[0] ? "true" : "false",
        g_settings.gemini_model,   /* [a-z0-9.-] only (validated on save) — JSON-safe */
        (unsigned) g_settings.inat_cv_enabled,
        g_settings.inat_key[0] ? "true" : "false",
        g_settings.inat_session[0] ? "true" : "false",
        g_settings.inat_user,   /* quote/backslash/control chars rejected on save — JSON-safe */
        g_settings.inat_pass[0] ? "true" : "false",
        g_settings.inat_loc,    /* [0-9.,-] only (validated on save) — JSON-safe */
        (unsigned) g_settings.ha_enabled,
        g_settings.ha_host,     /* quote/backslash/space rejected on save — JSON-safe */
        g_settings.ha_name,     /* quote/backslash/control chars rejected on save */
        (unsigned) g_settings.ha_port,
        (unsigned) g_settings.ha_interval_s,
        g_settings.ha_user,     /* same validation as ha_host */
        g_settings.ha_pass[0] ? "true" : "false",
        (unsigned) g_settings.sleep_mode, (unsigned) g_settings.sleep_probe_min);
    httpd_resp_send_chunk(req, buf, json_fit(__func__, n, sizeof(buf)));
    /* The `models` array used to be emitted here: the .tflite files on the
     * card, offered as choices for the `region` picker. Both are gone (v2.90) —
     * the on-device model went in 0.74.0 — which also takes an opendir of
     * /sd/model off every settings fetch. The format string above now closes
     * the JSON itself. */
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Numeric form field, clamped; absent/empty field keeps the current value. */
static long field_num(const char *body, const char *key, long lo, long hi, long cur)
{
    char v[16];
    form_field(body, key, v, sizeof(v));
    if (!v[0]) return cur;
    long n = strtol(v, NULL, 10);
    return n < lo ? lo : n > hi ? hi : n;
}

/* Make a pasted iNaturalist token robust (v2.35). The operator copies it from
 * inaturalist.org/users/api_token, which serves {"api_token":"eyJ..."} — so
 * accept the whole JSON (pull the value out) as well as the bare token, and
 * strip stray whitespace/quotes a copy-paste drags along. Without this a wrapped
 * or padded token is silently rejected (the '"' guard) and looks like it "won't
 * take". Operates in place; a bare JWT (base64url, no quotes) passes untouched. */
static void sanitize_inat_token(char *t)
{
    char *j = strstr(t, "\"api_token\"");     /* the quoted JSON key only */
    if (j) {
        j += strlen("\"api_token\"");
        while (*j && *j != ':') j++;
        if (*j == ':') j++;
        while (*j == ' ' || *j == '\t' || *j == '"') j++;
        memmove(t, j, strlen(j) + 1);
    }
    size_t n = strlen(t);                      /* trim trailing junk */
    while (n && (t[n-1] == '\n' || t[n-1] == '\r' || t[n-1] == ' ' ||
                 t[n-1] == '\t' || t[n-1] == '"'  || t[n-1] == '}' || t[n-1] == ','))
        t[--n] = '\0';
    char *s = t;                               /* trim leading junk */
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '"') s++;
    if (s != t) memmove(t, s, strlen(s) + 1);
}

/* Normalise a pasted _inaturalist_session cookie (v2.36): accept either the bare
 * value or a "_inaturalist_session=…" (or a full "a=b; _inaturalist_session=…")
 * copy, keep just the value, and drop any trailing "; other=…" and whitespace so
 * it is safe in a Cookie header. In place. */
static void sanitize_inat_cookie(char *c)
{
    char *k = strstr(c, "_inaturalist_session=");
    if (k) { k += strlen("_inaturalist_session="); memmove(c, k, strlen(k) + 1); }
    char *semi = strchr(c, ';');
    if (semi) *semi = '\0';
    size_t n = strlen(c);
    while (n && (c[n-1] == '\n' || c[n-1] == '\r' || c[n-1] == ' ' || c[n-1] == '\t'))
        c[--n] = '\0';
    char *s = c;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (s != c) memmove(c, s, strlen(s) + 1);
}

static esp_err_t h_settings_post(httpd_req_t *req)
{
    /* Sized with headroom: a body that overruns this is silently truncated,
     * which drops whichever fields land past the cut with no error anywhere.
     * A full save is ~330 B (~460 with the zone mask and a Claude key ~108
     * chars); an iNaturalist JWT (ikey) is ~300-800 chars and lands LAST, so the
     * buffer must clear it comfortably. Read with a LOOP — a >1 KB body spans
     * TCP segments and a single recv would grab only the first (the v1.89
     * empty-fields/partial-read class of bug). */
    char body[2048] = {0};
    int  cap = MIN(req->content_len, (int) sizeof(body) - 1), len = 0;
    while (len < cap) {
        int r = httpd_req_recv(req, body + len, cap - len);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        len += r;
    }
    body[len] = '\0';

    char mode[12], tz[48], ntp[64];
    form_field(body, "mode=",   mode,   sizeof(mode));
    form_field(body, "tz=",     tz,     sizeof(tz));
    form_field(body, "ntp=",    ntp,    sizeof(ntp));

    if (mode[0])
        g_settings.mode = strcmp(mode, "nestbox") == 0 ? MODE_NESTBOX : MODE_FEEDER;
    g_settings.motion_sensitivity  = field_num(body, "sens=", 0,   100,   g_settings.motion_sensitivity);
    g_settings.capture_count       = field_num(body, "ccnt=", 1,   10,    g_settings.capture_count);
    g_settings.capture_interval_ms = field_num(body, "civl=", 250, 10000, g_settings.capture_interval_ms);
    g_settings.cooldown_s          = field_num(body, "cool=", 1,   600,   g_settings.cooldown_s);
    g_settings.confidence_pct      = field_num(body, "conf=", 0,   100,   g_settings.confidence_pct);
    g_settings.sd_cap_pct          = field_num(body, "cap=",  50,  95,    g_settings.sd_cap_pct);
    g_settings.stream_quality      = field_num(body, "qual=", 5,   40,    g_settings.stream_quality);
    g_settings.ir_led_mode         = field_num(body, "ir=",   0,   1,     g_settings.ir_led_mode);
    /* Quarter turns only again (v2.87). The field is still DEGREES — rot_deg and
     * the s_rotd NVS key are unchanged from v2.83, so nothing migrates — but the
     * accepted set is back to 0/90/180/270. Snapped here, not just in the UI, so
     * an API caller or a restored settings file carrying a free angle lands on a
     * value the box can actually render instead of a half-supported one. */
    {
        int rq = field_num(body, "rot=", 0, 359, g_settings.rot_deg);
        g_settings.rot_deg = (uint16_t) (((rq + 45) / 90) * 90 % 360);
    }
    g_settings.mirror_h  = field_num(body, "mirh=", 0, 1,   g_settings.mirror_h);
    g_settings.mirror_v  = field_num(body, "mirv=", 0, 1,   g_settings.mirror_v);
    g_settings.region_filter       = field_num(body, "rfilt=", 0, 1,     g_settings.region_filter);
    /* Upper bound is what the DETECTED sensor can do, not a constant: one
     * firmware serves an OV2640 (UXGA) and an OV5640 (QSXGA), and accepting a
     * size this camera can't produce would just boot-degrade forever while the
     * Settings tab kept showing the request as if it had taken (v2.81). Falls
     * back to the full table when no camera answered, so a save with the sensor
     * down can't quietly clamp a valid choice to VGA. */
    {
        const camera_caps_t *cc = camera_caps();
        int res_max = cc->max_res == CAMERA_RES_NONE ? (int) camera_res_count() - 1
                                                     : (int) cc->max_res;
        g_settings.resolution      = field_num(body, "res=",  0, res_max, g_settings.resolution);
    }
    g_settings.contrast            = field_num(body, "contrast=", -2, 2, g_settings.contrast);
    g_settings.ae_level            = field_num(body, "ael=", -2, 2, g_settings.ae_level);
    g_settings.sharpness           = field_num(body, "sharp=", -3, 3, g_settings.sharpness);
    g_settings.denoise             = field_num(body, "dn=",   0,  8, g_settings.denoise);
    g_settings.focus_mode          = field_num(body, "fmode=", 0, 2, g_settings.focus_mode);
    g_settings.focus_pos           = field_num(body, "fpos=", 0, 1023, g_settings.focus_pos);
    if (tz[0] && !strchr(tz, '"'))
        strlcpy(g_settings.timezone, tz, sizeof(g_settings.timezone));
    if (ntp[0] && !strchr(ntp, '"') && !strchr(ntp, ' '))
        strlcpy(g_settings.ntp_server, ntp, sizeof(g_settings.ntp_server));
    g_settings.lang = (species_lang_t) field_num(body, "lang=", 0, 1, g_settings.lang);

    /* 8x8 detection-zone mask: 64-char '1'/'0' string, bit c = cell (§3.1).
     * Only applied when present and well-formed, so a partial POST (the Live
     * tab's zone save, or any other tab's save) leaves it untouched. */
    char zone[80];
    form_field(body, "zone=", zone, sizeof(zone));
    if (strlen(zone) == 64) {
        uint64_t m = 0;
        bool ok = true;
        for (int c = 0; c < 64; c++) {
            if (zone[c] == '1') m |= (1ULL << c);
            else if (zone[c] != '0') { ok = false; break; }
        }
        if (ok) g_settings.detect_zone = m;
    }
    g_settings.detect_zoom = field_num(body, "dzoom=", 0, 1, g_settings.detect_zoom);
    g_settings.mount = field_num(body, "mount=", MOUNT_CLOSE, MOUNT_DISTANT, g_settings.mount);
    g_settings.fast_shutter = field_num(body, "fshut=", 0, 1, g_settings.fast_shutter);
    g_settings.tta = field_num(body, "tta=", 0, 1, g_settings.tta);
    g_settings.detect_quarantine_s = field_num(body, "qtn=", 0, 3600, g_settings.detect_quarantine_s);

    /* Cloud classifier (§3.2.3). cprov selects the active provider (0 off, 1
     * Claude, 2 Gemini) — one at a time. An absent/empty ckey/gkey keeps that
     * stored key: the UI sends a key field only when the user actually typed a
     * new one, so saving any other setting (or restoring a backup, which carries
     * no key) can't wipe it. Deleting a key is an explicit act: ckeyclear /
     * gkeyclear, the Settings tab's "Forget stored key" buttons. Forgetting the
     * key of the currently-selected provider turns the selector off, since it
     * can no longer run. */
    g_settings.cloud_provider = field_num(body, "cprov=", 0, 2, g_settings.cloud_provider);
    /* `inat=`/`inatv=` (the periodic re-scan) are no longer parsed — v2.91. An
     * old export file still carrying them restores fine; they are ignored like
     * any other unknown field. */
    if (field_num(body, "ckeyclear=", 0, 1, 0) == 1) {
        g_settings.claude_key[0] = '\0';
        if (g_settings.cloud_provider == CLOUD_CLAUDE) g_settings.cloud_provider = CLOUD_OFF;
    } else {
        char ckey[160];   /* must exceed settings.claude_key so a real
                           * ~108-char sk-ant- key is never clipped here */
        form_field(body, "ckey=", ckey, sizeof(ckey));
        if (ckey[0] && !strchr(ckey, '"') && !strchr(ckey, '\\'))
            strlcpy(g_settings.claude_key, ckey, sizeof(g_settings.claude_key));
    }
    if (field_num(body, "gkeyclear=", 0, 1, 0) == 1) {
        g_settings.gemini_key[0] = '\0';
        if (g_settings.cloud_provider == CLOUD_GEMINI) g_settings.cloud_provider = CLOUD_OFF;
    } else {
        char gkey[160];
        form_field(body, "gkey=", gkey, sizeof(gkey));
        if (gkey[0] && !strchr(gkey, '"') && !strchr(gkey, '\\'))
            strlcpy(g_settings.gemini_key, gkey, sizeof(g_settings.gemini_key));
    }
    /* Gemini model id. Present-only (like the keys): a POST without gmdl leaves
     * it unchanged. An explicit empty value ("gmdl=") resets to the gemini.c
     * default. Validated to [a-z0-9.-] so it's safe both in the request URL and
     * echoed unescaped into the /api/settings JSON. */
    if (has_field(body, "gmdl=")) {
        char gmdl[64];
        form_field(body, "gmdl=", gmdl, sizeof(gmdl));
        bool ok = true;
        for (char *p = gmdl; *p; p++)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                  *p == '-' || *p == '.')) { ok = false; break; }
        if (ok) strlcpy(g_settings.gemini_model, gmdl, sizeof(g_settings.gemini_model));
    }

    /* iNaturalist online CV — the PRIMARY tier (§3.2.3). Same present-only token
     * handling as the cloud keys: an absent ikey keeps the stored JWT; an
     * explicit ikeyclear=1 forgets it (and turns the tier off). The JWT is long
     * (~300-800 chars), so extract it into a heap buffer, not the httpd stack. */
    g_settings.inat_cv_enabled = field_num(body, "inatcv=", 0, 1, g_settings.inat_cv_enabled);
    if (field_num(body, "ikeyclear=", 0, 1, 0) == 1) {
        g_settings.inat_key[0] = '\0';
        g_settings.inat_cv_enabled = 0;
    } else {
        char *ikey = malloc(sizeof(g_settings.inat_key) + 64);
        if (ikey) {
            form_field(body, "ikey=", ikey, sizeof(g_settings.inat_key) + 64);
            sanitize_inat_token(ikey);   /* accept the {"api_token":".."} JSON + strip paste junk */
            if (ikey[0] && !strchr(ikey, '"') && !strchr(ikey, '\\')) {
                strlcpy(g_settings.inat_key, ikey, sizeof(g_settings.inat_key));
                inat_token_changed();    /* new token → clear stale cooldown, take effect now */
            }
            free(ikey);
        }
    }
    /* iNaturalist session cookie (v2.36): present-only, like the keys. Used to
     * auto-refresh the JWT (POST /api/inat-refresh). isessclear=1 forgets it. */
    if (field_num(body, "isessclear=", 0, 1, 0) == 1) {
        g_settings.inat_session[0] = '\0';
    } else if (has_field(body, "isess=")) {
        char *isess = malloc(sizeof(g_settings.inat_session) + 64);
        if (isess) {
            form_field(body, "isess=", isess, sizeof(g_settings.inat_session) + 64);
            sanitize_inat_cookie(isess);
            if (isess[0] && !strchr(isess, '\r') && !strchr(isess, '\n'))
                strlcpy(g_settings.inat_session, isess, sizeof(g_settings.inat_session));
            free(isess);
        }
    }
    /* iNaturalist account credentials for the self-service login (v2.43). The
     * username is echoed back in the settings GET, so reject anything that would
     * break the JSON or an HTTP header; the password is write-only (never echoed,
     * only an ipass_set flag). iuserclear=1 forgets both. */
    if (field_num(body, "iuserclear=", 0, 1, 0) == 1) {
        g_settings.inat_user[0] = '\0';
        g_settings.inat_pass[0] = '\0';
    } else {
        if (has_field(body, "iuser=")) {
            char u[64];
            form_field(body, "iuser=", u, sizeof(u));
            if (!strchr(u, '"') && !strchr(u, '\\') && !strchr(u, '\r') && !strchr(u, '\n'))
                strlcpy(g_settings.inat_user, u, sizeof(g_settings.inat_user));
        }
        if (has_field(body, "ipass=")) {
            char p[64];
            form_field(body, "ipass=", p, sizeof(p));
            if (p[0] && !strchr(p, '\r') && !strchr(p, '\n'))
                strlcpy(g_settings.inat_pass, p, sizeof(g_settings.inat_pass));
        }
    }
    /* iNat geo hint "lat,lng" from the capital dropdown. Present-only. Validated
     * to [0-9.,-] so it is safe in the multipart request and the JSON echo. */
    if (has_field(body, "loc=")) {
        char loc[24];
        form_field(body, "loc=", loc, sizeof(loc));
        bool ok = true;
        for (char *p = loc; *p; p++)
            if (!((*p >= '0' && *p <= '9') || *p == '.' || *p == ',' || *p == '-')) { ok = false; break; }
        if (ok) strlcpy(g_settings.inat_loc, loc, sizeof(g_settings.inat_loc));
    }

    /* System Monitoring → Home Assistant over MQTT (§13). Host and username are
     * echoed back in the settings GET, so reject anything that would break that
     * JSON; the password is write-only and present-only, exactly like ipass —
     * an absent hapass keeps the stored one, so saving any other setting (or
     * restoring an export, which carries no password) cannot wipe it. */
    g_settings.ha_enabled = field_num(body, "haen=", 0, 1, g_settings.ha_enabled);
    g_settings.ha_port    = field_num(body, "haport=", 1, 65535, g_settings.ha_port);
    g_settings.ha_interval_s = field_num(body, "haiv=", HA_INTERVAL_MIN_S,
                                         HA_INTERVAL_MAX_S, g_settings.ha_interval_s);
    if (has_field(body, "haname=")) {
        /* HA device name (v3.78). Spaces are fine in HA; quotes, backslashes and
         * control characters would break the discovery JSON, so they are refused. */
        char n[40];
        form_field(body, "haname=", n, sizeof(n));
        bool ok = n[0] != '\0';
        for (const char *p = n; *p && ok; p++)
            if (*p == '"' || *p == '\\' || (unsigned char) *p < 0x20) ok = false;
        if (ok) strlcpy(g_settings.ha_name, n, sizeof(g_settings.ha_name));
    }
    if (has_field(body, "hahost=")) {
        char h[64];
        form_field(body, "hahost=", h, sizeof(h));
        if (!strchr(h, '"') && !strchr(h, '\\') && !strchr(h, ' ') &&
            !strchr(h, '\r') && !strchr(h, '\n'))
            strlcpy(g_settings.ha_host, h, sizeof(g_settings.ha_host));
        /* Clearing the broker address is how a stored broker password is
         * FORGOTTEN. Without this the password would be unremovable short of a
         * factory reset: it is present-only on save (blank means "keep"), so no
         * ordinary save could ever empty it. Same principle as ckeyclear and
         * iuserclear — a secret the device stores has to have a way out. */
        if (!g_settings.ha_host[0]) {
            g_settings.ha_user[0] = '\0';
            g_settings.ha_pass[0] = '\0';
            g_settings.ha_enabled = 0;
        }
    }
    if (has_field(body, "hauser=")) {
        char u[48];
        form_field(body, "hauser=", u, sizeof(u));
        if (!strchr(u, '"') && !strchr(u, '\\') && !strchr(u, '\r') && !strchr(u, '\n'))
            strlcpy(g_settings.ha_user, u, sizeof(g_settings.ha_user));
    }
    if (has_field(body, "hapass=")) {
        char p[64];
        form_field(body, "hapass=", p, sizeof(p));
        if (p[0] && !strchr(p, '\r') && !strchr(p, '\n'))
            strlcpy(g_settings.ha_pass, p, sizeof(g_settings.ha_pass));
    }

    /* Night sleep (§14). Changing the mode takes effect on the night task's
     * next pass (<=30 s); switching it to off wakes the box there rather than
     * here, so there is one place that owns camera power. */
    g_settings.sleep_mode      = field_num(body, "night=",  0, 2,  g_settings.sleep_mode);
    g_settings.sleep_probe_min = field_num(body, "nprobe=", 1, 120, g_settings.sleep_probe_min);

    /* Address from the backup (1.5.42). "static" restores the old fixed IP;
     * "dhcp" puts the unit back on DHCP. A static address that fails the same
     * IPv4 check as POST /api/ipconfig/save is ignored, so a damaged file cannot
     * take the box off the network. The box reboots onto the new address only
     * when it actually differs, so restoring the same file twice is harmless. */
    char ipmode[12] = "";
    form_field(body, "ipmode=", ipmode, sizeof(ipmode));
    if (ipmode[0]) {
        bool want_static = strcmp(ipmode, "static") == 0;
        char ip[16] = "", mask[16] = "", gw[16] = "", dns[16] = "";
        form_field(body, "ip=",   ip,   sizeof(ip));
        form_field(body, "mask=", mask, sizeof(mask));
        form_field(body, "gw=",   gw,   sizeof(gw));
        form_field(body, "dns=",  dns,  sizeof(dns));
        esp_ip4_addr_t a;
        bool valid = !want_static ||
            (esp_netif_str_to_ip4(ip,   &a) == ESP_OK &&
             esp_netif_str_to_ip4(mask, &a) == ESP_OK &&
             (gw[0]  == '\0' || esp_netif_str_to_ip4(gw,  &a) == ESP_OK) &&
             (dns[0] == '\0' || esp_netif_str_to_ip4(dns, &a) == ESP_OK));
        if (!valid) {
            ESP_LOGW(TAG, "restore: static IP in backup is invalid - keeping current address");
        } else {
            bool changed = (want_static != g_ipcfg_static);
            if (want_static) {
                changed = changed || strcmp(ip, g_ipcfg_ip) != 0 || strcmp(mask, g_ipcfg_mask) != 0 ||
                          strcmp(gw, g_ipcfg_gw) != 0 || strcmp(dns, g_ipcfg_dns) != 0;
            }
            if (changed) {
                g_ipcfg_static = want_static;
                if (want_static) {
                    strlcpy(g_ipcfg_ip,   ip,   sizeof(g_ipcfg_ip));
                    strlcpy(g_ipcfg_mask, mask, sizeof(g_ipcfg_mask));
                    strlcpy(g_ipcfg_gw,   gw,   sizeof(g_ipcfg_gw));
                    strlcpy(g_ipcfg_dns,  dns,  sizeof(g_ipcfg_dns));
                }
                g_ipcfg_save_requested = true;   /* wifi task persists and reboots */
                ESP_LOGI(TAG, "restore: address changes to %s", want_static ? ip : "DHCP");
            }
        }
    }

    settings_save();

    /* Apply live — no reboot (FSD §5) */
    setenv("TZ", g_settings.timezone, 1);
    tzset();
    camera_set_quality(g_settings.stream_quality);   /* no-op without camera */
    camera_set_view(g_settings.rot_deg,              /* no-op without camera */
                    g_settings.mirror_h, g_settings.mirror_v);
    camera_set_contrast(g_settings.contrast);        /* no-op without camera */
    camera_set_ae_level(g_settings.ae_level);        /* no-op without camera */
    /* Sensor-gated: these return ESP_ERR_NOT_SUPPORTED on an OV2640 rather
     * than failing, and the Settings tab doesn't show the controls there. */
    camera_set_sharpness(g_settings.sharpness);
    camera_set_denoise(g_settings.denoise);
    /* Switching focus ON needs the AF firmware downloaded to the sensor, which
     * only happens in caps_probe at camera_init — so OFF→AUTO/MANUAL takes a
     * reboot the first time. Applying it here still covers every later change
     * (mode swaps and manual-position nudges) without one. */
    camera_set_focus(g_settings.focus_mode, g_settings.focus_pos);
    /* fast_shutter is applied by motion.c's ambient-dark check (FSD v1.38),
     * not here — it only engages when the scene actually reads dark, and
     * forcing it unconditionally on every save is what caused v1.37's
     * daytime overexposure bug */
    /* resolution is applied at camera_init — needs a reboot (FSD §5) */
    wifi_restart_sntp();                             /* no-op before first connect */
    /* System Monitoring (§13): rebuild the MQTT client so a changed broker,
     * credential or the enable toggle itself takes effect now rather than at
     * the next reboot. A no-op when the feature is and stays off. */
    ha_apply();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* GET /api/ha-status — live state of the Home Assistant MQTT client (§13).
 * MQTT fails silently by nature: a wrong password or an unreachable broker
 * simply means no entities ever appear in HA, with nothing on the box to say
 * why. This is what the Settings tab's "Check connection" button reads. */
/* GET /api/night — night-sleep state (§14). POST — wake now and hold off
 * re-sleeping, so inspecting the box after dark doesn't fight the scheduler. */
static esp_err_t h_night(httpd_req_t *req)
{
    if (req->method == HTTP_POST) night_wake_now();
    char buf[200];
    snprintf(buf, sizeof(buf),
             "{\"mode\":%u,\"state\":\"%s\",\"asleep\":%s,\"asleepS\":%d,"
             "\"luma\":%d,\"contrast\":%d,\"peak\":%d,\"dark\":%s,\"probeMin\":%u,\"camAsleep\":%s,"
             /* Why an enabled box is still awake — without it, "online" while
              * dark is indistinguishable from a broken scheduler (§14). */
             "\"hold\":\"%s\"}",
             (unsigned) g_settings.sleep_mode, night_state_str(),
             night_asleep() ? "true" : "false", night_asleep_s(),
             night_last_luma(), motion_ambient_contrast(), motion_ambient_peak(),
             motion_ambient_dark() ? "true" : "false",
             (unsigned) g_settings.sleep_probe_min,
             camera_asleep() ? "true" : "false",
             night_hold_reason());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

static esp_err_t h_ha_status(httpd_req_t *req)
{
    char buf[640], err[80];
    json_escape(err, sizeof(err), ha_last_error());
    int n = snprintf(buf, sizeof(buf),
             "{\"enabled\":%s,\"connected\":%s,\"published\":%u,\"error\":\"%s\","
             "\"visits\":%lu,\"falsePos\":%lu}",
             ha_enabled() ? "true" : "false",
             ha_connected() ? "true" : "false",
             ha_publish_count(), err,
             (unsigned long) ha_visits_total(), (unsigned long) ha_false_pos());
    json_fit(__func__, n, sizeof(buf));   /* log if it clipped; sendstr is safe */
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* GET /api/inat/daily — today's iNaturalist counters (1.5.40): calls made,
 * frames uploaded, live events scored and events declined. `day` is empty
 * until SNTP has set the clock; the counters then restart at the local
 * midnight rollover. */
static esp_err_t h_inat_daily(httpd_req_t *req)
{
    char day[12] = "";
    uint32_t calls = 0, uploads = 0, events = 0, declined = 0;
    classify_inat_daily(day, sizeof(day), &calls, &uploads, &events, &declined);
    char buf[160];
    int n = snprintf(buf, sizeof(buf),
             "{\"day\":\"%s\",\"calls\":%lu,\"uploads\":%lu,\"events\":%lu,\"declined\":%lu}",
             day, (unsigned long) calls, (unsigned long) uploads,
             (unsigned long) events, (unsigned long) declined);
    json_fit(__func__, n, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* GET /api/settings/export — download every setting as one form-urlencoded
 * blob, byte-identical to the body POST /api/settings accepts. Restoring is
 * just POSTing this file back (the UI does it), so the restore path reuses that
 * handler's full validation/clamping — no second, drift-prone parser. Purpose:
 * survive an NVS wipe (portal reset / boot-button erase) without hand-re-tuning
 * (FSD §5). tz/ntp are emitted raw; their only special chars (,./-) pass
 * url_decode untouched. An older file still carrying `region=`/`ondev=` restores
 * fine — h_settings_post simply ignores fields it no longer parses. */
static esp_err_t h_settings_export(httpd_req_t *req)
{
    char zone[65];
    for (int c = 0; c < 64; c++)
        zone[c] = (g_settings.detect_zone >> c) & 1ULL ? '1' : '0';
    zone[64] = '\0';
    /* The API keys are deliberately NOT exported: they are billable secrets and
     * this file gets mailed around and dropped into cloud folders. Omitting
     * ckey/gkey reads as "keep current" on restore (see h_settings_post), so the
     * only cost is re-pasting a key after an NVS wipe. */
    char buf[1280]; /* v2.81 added sharp/dn/fmode/fpos, ~32 B; v3.03 added the
                        four exported System Monitoring fields, up to ~140 B
                        with a 64-char broker host and a 48-char username;
                        v3.94 added the static IP block, ~110 B */
    int n = snprintf(buf, sizeof(buf),
        "mode=%s&sens=%u&ccnt=%u&civl=%u&cool=%u&conf=%u&cap=%u&qual=%u&ir=%u"
        "&rot=%u&mirh=%u&mirv=%u&rfilt=%u&res=%u&contrast=%d&ael=%d"
        "&sharp=%d&dn=%u&fmode=%u&fpos=%u&tz=%s&ntp=%s"
        "&lang=%u&zone=%s&dzoom=%u&mount=%u&fshut=%u&tta=%u&qtn=%u&cprov=%u&gmdl=%s"
        "&inatcv=%u&loc=%s"
        /* System Monitoring (§13): the broker address, port, username and the
         * enable flag travel with the backup, but hapass does NOT — same rule
         * as the API keys above, and omitting it reads as "keep current" on
         * restore. A restored box therefore reconnects by itself unless the
         * broker needs a password, which is re-entered once. */
        "&haen=%u&hahost=%s&haport=%u&hauser=%s"
        "&night=%u&nprobe=%u"
        /* Address (1.5.42): a backup restored onto a fresh board puts the unit
         * back on its old address. ipmode is "static" or "dhcp"; the ip fields
         * are only meaningful when static, and are sent either way. */
        "&ipmode=%s&ip=%s&mask=%s&gw=%s&dns=%s",
        g_settings.mode == MODE_FEEDER ? "feeder" : "nestbox",
        g_settings.motion_sensitivity, g_settings.capture_count,
        g_settings.capture_interval_ms, g_settings.cooldown_s,
        g_settings.confidence_pct, g_settings.sd_cap_pct, g_settings.stream_quality,
        g_settings.ir_led_mode, (unsigned) g_settings.rot_deg,
        (unsigned) g_settings.mirror_h, (unsigned) g_settings.mirror_v,
        (unsigned) g_settings.region_filter, (unsigned) g_settings.resolution,
        (int) g_settings.contrast, (int) g_settings.ae_level,
        (int) g_settings.sharpness, (unsigned) g_settings.denoise,
        (unsigned) g_settings.focus_mode, (unsigned) g_settings.focus_pos,
        g_settings.timezone, g_settings.ntp_server,
        (unsigned) g_settings.lang, zone, (unsigned) g_settings.detect_zoom,
        (unsigned) g_settings.mount,
        (unsigned) g_settings.fast_shutter, (unsigned) g_settings.tta,
        (unsigned) g_settings.detect_quarantine_s,
        (unsigned) g_settings.cloud_provider,
        g_settings.gemini_model,
        (unsigned) g_settings.inat_cv_enabled,
        g_settings.inat_loc,
        (unsigned) g_settings.ha_enabled, g_settings.ha_host,
        (unsigned) g_settings.ha_port, g_settings.ha_user,
        (unsigned) g_settings.sleep_mode, (unsigned) g_settings.sleep_probe_min,
        g_ipcfg_static ? "static" : "dhcp",
        g_ipcfg_ip, g_ipcfg_mask, g_ipcfg_gw, g_ipcfg_dns);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=birdbox-settings.cfg");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* POST /api/detect — enable/disable motion detection at runtime for
 * maintenance (FSD §5). Body: enabled=0|1 (absent ⇒ keep current). Runtime
 * only — detection always resumes enabled after a reboot. Replies with the
 * resulting state so the caller can reconcile. */
static esp_err_t h_detect(httpd_req_t *req)
{
    char body[32] = {0};
    int  len = MIN(req->content_len, (int) sizeof(body) - 1);
    if (len > 0) httpd_req_recv(req, body, len);
    bool en = field_num(body, "enabled=", 0, 1, motion_detection_enabled() ? 1 : 0);
    motion_set_detection_enabled(en);
    ESP_LOGI(TAG, "motion detection %s via API", en ? "enabled" : "disabled");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, en ? "{\"enabled\":true}" : "{\"enabled\":false}");
    return ESP_OK;
}

/* GET /api/status — minimal for now, grows with the subsystems (FSD §6) */
static esp_err_t h_status(httpd_req_t *req)
{
    char ip[16] = "";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK)
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));

    wifi_ap_record_t ap = {0};
    int rssi = 0, ch = 0;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) { rssi = ap.rssi; ch = ap.primary; }

    uint64_t sd_total, sd_free;
    storage_get_info(&sd_total, &sd_free);

    char species[80];
    species_localize(classify_last_species(), classify_last_latin(),
                      g_settings.lang, species, sizeof(species));

    char tstr[24]; const char *tsrc;
    device_time(tstr, sizeof(tstr), &tsrc);

    char upd_latest[16], upd_err[8];
    update_check_latest(upd_latest, sizeof(upd_latest));   /* digits and dots only */
    update_check_error(upd_err, sizeof(upd_err));          /* fixed short tags */

    float tc_now = 0;
    therm_level_t tl_now = therm_sample(&tc_now);
    char buf[1200];  /* grew with spFile/clsBusy/fastBird, two long capture paths, queue, update check */
    snprintf(buf, sizeof(buf),
        "{\"name\":\"%s\",\"version\":\"%s\",\"proto\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"ch\":%d,"
        "\"heap\":%lu,\"uptime\":%lld,\"portal\":%s,\"wifiReconnects\":%lu,"
        "\"sdPresent\":%s,\"sdTotalMB\":%llu,\"sdFreeMB\":%llu,\"sdWriteOk\":%s,"
        "\"time\":\"%s\",\"clockSrc\":\"%s\","
        "\"motion\":%s,\"detect\":%s,\"quarantineS\":%u,"
        "\"streamUsed\":%d,\"streamMax\":%d,\"tempC\":%.1f,\"tempLevel\":%d,\"camAsleep\":%s,\"streamFpsEff\":%d,"
        "\"events\":%lu,\"lastEvent\":\"%s\",\"species\":\"%s\",\"spConf\":%u,"
        "\"spLive\":%s,\"evStart\":%lu,\"clsSeq\":%lu,\"spFile\":\"%s\","
        "\"clsBusy\":%s,\"fastBird\":%s,\"cooldownS\":%u,"
        "\"clsQ\":%u,\"clsQMax\":%u,\"clsQPeak\":%u,\"clsQDrops\":%lu,"
        "\"lastFrames\":%d,\"lastFast\":%d,"
        "\"latest\":\"%s\",\"updAvail\":%s,\"updAgeS\":%ld,\"updErr\":\"%s\"}",
        FIRMWARE_NAME, FIRMWARE_VERSION, FIRMWARE_PROTO, ip, rssi, ch,
        (unsigned long) esp_get_free_heap_size(),
        esp_timer_get_time() / 1000000,
        wifi_in_portal_mode() ? "true" : "false",
        (unsigned long) g_wifi_disconnect_count,
        storage_sd_present() ? "true" : "false",
        sd_total / (1024 * 1024), sd_free / (1024 * 1024),
        storage_last_write_ok() ? "true" : "false",
        tstr, tsrc,
        motion_active() ? "true" : "false",
        motion_detection_enabled() ? "true" : "false",
        (unsigned) motion_quarantine_remaining_s(),
        s_stream_clients, STREAM_MAX_CLIENTS,
        tc_now, (int) tl_now, camera_asleep() ? "true" : "false", s_stream_fps_eff,
        (unsigned long) capture_event_count(),
        capture_last_event_path(),
        classify_last_species()[0] ? species : "",
        (unsigned) classify_last_confidence(),
        classify_last_event_identified() ? "true" : "false",
        (unsigned long) motion_trigger_count(),
        (unsigned long) classify_result_seq(),
        classify_last_file(),   /* "/captures/DATE/FILE.jpg" — device-generated, JSON-safe */
        classify_busy() ? "true" : "false",
        classify_fastfallback_active() ? "true" : "false",
        (unsigned) motion_cooldown_remaining_s(),
        (unsigned) classify_queue_depth(), (unsigned) classify_queue_max(),
        (unsigned) classify_queue_peak(), (unsigned long) classify_queue_drops(),
        capture_last_frames(), capture_last_fast(),
        upd_latest, update_check_available() ? "true" : "false",
        update_check_age_s(), upd_err);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* GET /api/motion — tiny, fast-poll signal for the live-view motion border
 * (FSD §3.3). `n` = motion_trigger_count(): a rising edge means a new detection
 * fired, which the live tab flashes as a 1 s red frame border. `a` = an event
 * is capturing right now; `q` = boot-quarantine seconds left. Deliberately
 * separate from /api/status so the live view can poll it ~2 Hz cheaply. */
static esp_err_t h_motion(httpd_req_t *req)
{
    /* `c` = 8x8 trigger-cell mask as a 64-char '1'/'0' string, bit c = cell
     * (row c/8, col c%8) — same layout as the settings "zone" mask, so the live
     * overlay reuses the grid geometry. Marks the winning cluster of the last
     * detection so the UI can highlight exactly which boxes fired. */
    uint64_t cells = motion_trigger_cells();
    char cbuf[65];
    for (int c = 0; c < 64; c++) cbuf[c] = (cells >> c) & 1ULL ? '1' : '0';
    cbuf[64] = '\0';
    char buf[560];   /* mask + cluster/reject + live + grab/decode/capture (v3.27) */
    snprintf(buf, sizeof(buf),
             "{\"n\":%lu,\"a\":%s,\"q\":%u,\"c\":\"%s\","
             "\"cap\":%d,\"cells\":%d,\"rej\":%d,\"rejN\":%lu,"
             "\"frames\":%lu,\"loopMs\":%ld,\"decErr\":%lu,"
             "\"livePct\":%d,\"liveClust\":%d,\"liveCells\":%d,"
             "\"thr\":%d,\"gstep\":%s,"
             "\"grabMs\":%ld,\"grabMax\":%ld,\"decMs\":%ld,\"decMax\":%ld,\"capMs\":%ld,\"capMax\":%ld,\"subMs\":%ld,\"subMax\":%ld}",
             (unsigned long) motion_trigger_count(),
             motion_active() ? "true" : "false",
             (unsigned) motion_quarantine_remaining_s(), cbuf,
             motion_cluster_cap(), motion_cluster_cells(),
             motion_reject_cells(), (unsigned long) motion_reject_count(),
             (unsigned long) motion_frames(), (long) motion_loop_ms(),
             (unsigned long) motion_decode_fails(),
             motion_live_pct(), motion_live_cluster(), motion_live_cells(),
             motion_live_thr(), motion_live_gstep() ? "true" : "false",
             (long) motion_grab_ms(), (long) motion_grab_max_ms(),
             (long) motion_decode_ms(), (long) motion_decode_max_ms(),
             (long) motion_capture_ms(), (long) motion_capture_max_ms(),
             (long) capture_submit_ms(), (long) capture_submit_max_ms());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* Why the chip last rebooted (FSD §5): "panic"/"wdt" point at a firmware
 * fault, "brownout" at power, "software" is OTA/reboot-button — first
 * question to answer when a unit restarts unexpectedly in the field. */
static const char *reset_reason_str(void)
{
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "power-on";
        case ESP_RST_EXT:       return "external-pin";
        case ESP_RST_SW:        return "software";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "int-wdt";
        case ESP_RST_TASK_WDT:  return "task-wdt";
        case ESP_RST_WDT:       return "wdt";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        default:                return "unknown";
    }
}

/* Hardware identity, for the Debug tab's Hardware card (v2.76).
 *
 * Why this exists: the box reported its firmware but nothing about the silicon
 * underneath, so a candidate board that boot-loops before the web server ever
 * starts could not be compared against the known-good reference unit without a
 * serial cable. The fields chosen are exactly the ones that decide whether a
 * given ESP32-S3 module can run BirdBox at all: the chip's embedded-PSRAM
 * feature bit, the PSRAM mode/speed this image was built for, and whether the
 * PSRAM actually initialised. They line up 1:1 with what esptool prints, so a
 * board's HTTP answer can be read against a bench log directly.
 *
 * Writes a JSON fragment (no braces, leading comma) for splicing into sysinfo. */
static void hw_info_json(char *out, size_t out_sz)
{
    esp_chip_info_t ci;
    esp_chip_info(&ci);

    const char *model;
    switch (ci.model) {
        case CHIP_ESP32:   model = "ESP32";    break;
        case CHIP_ESP32S2: model = "ESP32-S2"; break;
        case CHIP_ESP32S3: model = "ESP32-S3"; break;
        default:           model = CONFIG_IDF_TARGET; break;
    }

    /* Same feature list esptool reports, so the two can be compared by eye.
     * "embedded PSRAM" is the one that answers the module-variant question. */
    char feat[96];
    int fl = 0;
    feat[0] = '\0';
    #define HWFEAT(bit, name) \
        if (ci.features & (bit)) \
            fl += snprintf(feat + fl, sizeof(feat) - fl, "%s%s", fl ? ", " : "", name)
    HWFEAT(CHIP_FEATURE_WIFI_BGN,  "WiFi");
    HWFEAT(CHIP_FEATURE_BT,        "BT");
    HWFEAT(CHIP_FEATURE_BLE,       "BLE");
    HWFEAT(CHIP_FEATURE_EMB_FLASH, "embedded flash");
    HWFEAT(CHIP_FEATURE_EMB_PSRAM, "embedded PSRAM");
    #undef HWFEAT
    if (!fl) snprintf(feat, sizeof(feat), "none reported");

    uint32_t fsize = 0, fid = 0;
    esp_flash_get_size(NULL, &fsize);
    esp_flash_read_id(NULL, &fid);

    /* Configured mode/speed come from Kconfig (what this image asks the module
     * for); psramMB is what the driver actually found and sized at boot. A
     * nonzero configured mode with psramMB 0 is the signature of PSRAM that
     * enumerated but failed — the exact case this card was added to diagnose. */
#if CONFIG_SPIRAM
    /* Must be #if, not a C ternary: classic ESP32 has quad-only PSRAM, so
     * CONFIG_SPIRAM_MODE_OCT is undefined there and using it in an expression is
     * a hard error (in #if an undefined macro is just 0). */
    #if CONFIG_SPIRAM_MODE_OCT
    const char *pmode  = "octal";
    #else
    const char *pmode  = "quad";
    #endif
    int         pspeed = CONFIG_SPIRAM_SPEED;
    unsigned    pmb    = esp_psram_is_initialized()
                         ? (unsigned) (esp_psram_get_size() / (1024 * 1024)) : 0;
#else
    const char *pmode  = "disabled";
    int         pspeed = 0;
    unsigned    pmb    = 0;
#endif

    /* CONFIG_ESPTOOLPY_FLASHMODE is the *image header* mode, which IDF pins to
     * "dio" even on a QIO build (the ROM loads in DIO; the flash driver
     * switches to QIO at runtime). Report the Kconfig booleans instead, or the
     * Debug card cannot tell the two apart — and on octal-PSRAM boards that
     * distinction is the difference between booting and a silent boot loop. */
#if CONFIG_ESPTOOLPY_FLASHMODE_QIO
    const char *fmode = "qio";
#elif CONFIG_ESPTOOLPY_FLASHMODE_QOUT
    const char *fmode = "qout";
#elif CONFIG_ESPTOOLPY_FLASHMODE_DOUT
    const char *fmode = "dout";
#else
    const char *fmode = "dio";
#endif

    const esp_app_desc_t *ad = esp_app_get_description();

    snprintf(out, out_sz,
        ",\"chipModel\":\"%s\",\"chipRev\":\"v%u.%u\",\"chipCores\":%u,"
        "\"chipFeat\":\"%s\",\"chipEmbPsram\":%s,\"cpuMhz\":%d,"
        "\"flashMB\":%u,\"flashId\":\"0x%06lx\",\"flashMode\":\"%s\",\"flashFreq\":\"%s\","
        "\"psramMode\":\"%s\",\"psramSpeedMhz\":%d,\"psramMB\":%u,"
        "\"idfVer\":\"%s\",\"buildDate\":\"%s %s\"",
        model,
        (unsigned) (ci.revision / 100), (unsigned) (ci.revision % 100),
        (unsigned) ci.cores, feat,
        (ci.features & CHIP_FEATURE_EMB_PSRAM) ? "true" : "false",
        CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        (unsigned) (fsize / (1024 * 1024)), (unsigned long) fid,
        fmode, CONFIG_ESPTOOLPY_FLASHFREQ,
        pmode, pspeed, pmb,
        ad ? ad->idf_ver : "?",
        ad ? ad->date : "?", ad ? ad->time : "?");
}

/* GET /api/sysinfo — Debug tab: heap/low-water/uptime/reconnects, WiFi link,
 * SD card health, camera sensor status, last-inference timing, hardware
 * identity (FSD §5, §6) */
static esp_err_t h_sysinfo(httpd_req_t *req)
{
    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    wifi_ap_record_t ap = {0};
    int rssi = 0, ch = 0;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) { rssi = ap.rssi; ch = ap.primary; }
    char apssid[70];
    json_escape(apssid, sizeof(apssid), (char *) ap.ssid);
    char tstr[24]; const char *tsrc;
    device_time(tstr, sizeof(tstr), &tsrc);

    uint64_t sd_total, sd_free;
    storage_get_info(&sd_total, &sd_free);
    char card[24];
    storage_get_card_name(card, sizeof(card));

    int64_t now_us = esp_timer_get_time();

    /* Live httpd socket usage — the diagnostic for the "reboot cures sluggishness"
     * root cause (FSD v2.13). If httpdSock climbs toward httpdSockMax over hours,
     * the pool is congesting; healthy is a handful. */
    int httpd_sock = -1;
    if (s_httpd) {
        int fds[HTTPD_MAX_SOCKETS];
        size_t nfds = HTTPD_MAX_SOCKETS;
        if (httpd_get_client_list(s_httpd, &nfds, fds) == ESP_OK) httpd_sock = (int) nfds;
    }

    uint32_t g_grb_count = 0, g_grb_block = 0, g_grb_free = 0, g_grb_uptime = 0;
    guard_last_reboot(&g_grb_count, &g_grb_block, &g_grb_free, &g_grb_uptime);

    char hw[512];
    hw_info_json(hw, sizeof(hw));

    /* buf grew with the hardware fragment (v2.76) — snprintf truncates silently,
     * so this must stay ahead of the format above plus hw[]. */
    /* static: this handler runs only on the httpd task, and the 1.5.43 maxima and
     * day totals took the stack copy past what is comfortable. v2.81 added the cam*
     * fields ~130 B; v3.18 the clsQ* set ~60 B. */
    static char buf[3072];
    int32_t gmb = 0, gmd = 0, dmb = 0, dmd = 0, lmb = 0, lmd = 0, cmb = 0, cmd = 0;
    int32_t smb = 0, smd = 0, qpb = 0, qpd = 0, hmb = 0, hmd = 0;
    dstat_get(DS_GRAB_MS, &gmb, &gmd);
    dstat_get(DS_DECODE_MS, &dmb, &dmd);
    dstat_get(DS_LOOP_MS, &lmb, &lmd);
    dstat_get(DS_CAPTURE_MS, &cmb, &cmd);
    dstat_get(DS_SUBMIT_MS, &smb, &smd);
    dstat_get(DS_QUEUE_PEAK, &qpb, &qpd);
    dstat_get(DS_HEAP_FREE, &hmb, &hmd);
    int n = snprintf(buf, sizeof(buf),
        "{\"heap\":%lu,\"heapMin\":%lu,\"heapMinAgo\":%lld,"
        "\"heapInt\":%lu,\"heapIntBig\":%lu,\"heapPsram\":%lu,\"heapPsramBig\":%lu,"
        "\"uptime\":%lld,"
        "\"resetReason\":\"%s\","
        "\"wifiDisc\":%lu,\"wifiDiscAgo\":%lld,\"mac\":\"%s\",\"rssi\":%d,\"ch\":%d,"
        "\"apSsid\":\"%s\",\"time\":\"%s\",\"clockSrc\":\"%s\","
        "\"sdPresent\":%s,\"sdCard\":\"%s\",\"sdTotalMB\":%llu,\"sdFreeMB\":%llu,"
        "\"sdWriteOk\":%s,\"sdRemounts\":%lu,"
        "\"camPresent\":%s,\"camPid\":%d,\"camRes\":\"%s\",\"camQuality\":%u,"
        /* Sensor identity + capabilities (v2.81): one firmware runs OV2640 and
         * OV5640 boards, so "which camera is in this box" is a runtime answer
         * the Debug card has to ask for. */
        "\"camName\":\"%s\",\"camMaxResStr\":\"%s\",\"camSharp\":%s,"
        "\"camDenoise\":%s,\"camAF\":%s,\"camFocusLocked\":%s,"
        "\"camAFErr\":\"%s\","
        "\"camRecoveries\":%lu,\"camRecoveryAgo\":%d,\"camFault\":%s,"
        "\"camFaultClears\":%lu,"
        "\"socTempC\":%.1f,\"motionTriggers\":%lu,"
        "\"lastInferenceMs\":%ld,\"inatMs\":%ld,\"sdReadMs\":%ld,\"sdReadMax\":%ld,\"clsUploads\":%ld,\"clsCalls\":%ld,\"clsModel\":\"%s\",\"clsLabels\":%d,\"clsRegion\":%d,\"clsRfilt\":%u,"
        "\"httpdSock\":%d,\"httpdSockMax\":%d,\"inatCooldown\":%d,"
        "\"clsQ\":%u,\"clsQMax\":%u,\"clsQPeak\":%u,\"clsQDrops\":%lu,"
        /* heapIntBig8 = the guard's EXACT metric (INTERNAL|8BIT), which heapIntBig
         * (INTERNAL only) does not match; guard* = the last guard-fire snapshot,
         * so a "software" reset is provably a guard reboot, not a crash (v2.55). */
        "\"heapIntBig8\":%lu,\"guardReboots\":%lu,\"guardBlock\":%lu,"
        "\"guardFree\":%lu,\"guardUptime\":%lu,"
        "\"fastLastMs\":%lu,\"fastAvgMs\":%lu,"
        /* Since-boot and today's worst cases, and today's counts (1.5.43). */
        "\"grabMax\":%ld,\"grabMaxDay\":%ld,\"decodeMax\":%ld,\"decodeMaxDay\":%ld,"
        "\"loopMax\":%ld,\"loopMaxDay\":%ld,\"captureMax\":%ld,\"captureMaxDay\":%ld,"
        "\"submitMax\":%ld,\"submitMaxDay\":%ld,\"clsQPeakDay\":%ld,\"heapMinDay\":%ld,"
        "\"wifiRecDay\":%lu,\"eventsDay\":%lu,\"triggersDay\":%lu,\"camRecDay\":%lu,"
        "\"rejectedDay\":%lu,\"clsDropsDay\":%lu,"
        "\"visitsToday\":%lu,\"visitsTotal\":%lu%s}",
        (unsigned long) esp_get_free_heap_size(),
        (unsigned long) g_heap_min,
        (long long) ((now_us - g_heap_min_ts_us) / 1000000),
        (unsigned long) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned long) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned long) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        (unsigned long) heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
        now_us / 1000000,
        reset_reason_str(),
        (unsigned long) g_wifi_disconnect_count,
        g_wifi_last_disc_ts_us ? (long long) ((now_us - g_wifi_last_disc_ts_us) / 1000000) : -1,
        mac_str, rssi, ch, apssid, tstr, tsrc,
        storage_sd_present() ? "true" : "false", card,
        sd_total / (1024 * 1024), sd_free / (1024 * 1024),
        storage_last_write_ok() ? "true" : "false",
        (unsigned long) storage_remount_count(),
        camera_available() ? "true" : "false", camera_get_pid(),
        camera_framesize_str(), g_settings.stream_quality,
        camera_caps()->name,
        camera_caps()->max_res == CAMERA_RES_NONE ? ""
            : camera_res_str(camera_caps()->max_res),
        camera_caps()->sharpness ? "true" : "false",
        camera_caps()->denoise   ? "true" : "false",
        camera_caps()->autofocus ? "true" : "false",
        camera_focus_locked()    ? "true" : "false",
        camera_af_error(),   /* fixed set of literals + esp_err_to_name — JSON-safe */
        (unsigned long) camera_recovery_count(), camera_last_recovery_ago_s(),
        camera_fault() ? "true" : "false",
        (unsigned long) camera_fault_clears(),
        soc_temp_c(), (unsigned long) motion_trigger_count(),
        (long) classify_last_duration_ms(), (long) inat_last_duration_ms(),
        (long) classify_sd_read_ms(), (long) classify_sd_read_max_ms(),
        (long) classify_last_uploads(), (long) classify_last_calls(),
        /* clsRegion = the real "Norway only" allowlist size (species_i18n.c's
         * NO_NAMES via species_in_region) — NOT target_species.h; clsLabels is
         * that 31-entry relabel/cloud vocabulary (v2.71). */
        classify_model_name(), classify_label_count(),
        (int) species_region_count(), (unsigned) g_settings.region_filter,
        httpd_sock, HTTPD_MAX_SOCKETS, inat_cooldown_s(),
        (unsigned) classify_queue_depth(), (unsigned) classify_queue_max(),
        (unsigned) classify_queue_peak(), (unsigned long) classify_queue_drops(),
        (unsigned long) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned long) g_grb_count, (unsigned long) g_grb_block,
        (unsigned long) g_grb_free, (unsigned long) g_grb_uptime,
        (unsigned long) motion_fast_last_ms(), (unsigned long) motion_fast_avg_ms(),
        (long) gmb, (long) gmd, (long) dmb, (long) dmd,
        (long) lmb, (long) lmd, (long) cmb, (long) cmd,
        (long) smb, (long) smd, (long) qpd, (long) hmd,
        (unsigned long) dstat_total_today(DT_WIFI_REC, g_wifi_disconnect_count),
        (unsigned long) dstat_total_today(DT_EVENTS, capture_event_count()),
        (unsigned long) dstat_total_today(DT_TRIGGERS, motion_trigger_count()),
        (unsigned long) dstat_total_today(DT_CAM_RECOVERIES, camera_recovery_count()),
        (unsigned long) dstat_total_today(DT_REJECTED, motion_reject_count()),
        (unsigned long) dstat_total_today(DT_CLS_DROPS, classify_queue_drops()),
        (unsigned long) ha_visits_today(), (unsigned long) ha_visits_total(),
        hw);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* POST /ota/upload — raw .bin upload (FSD §8), RemoteStart pattern: writes
 * to the inactive OTA slot and only switches the boot partition after a
 * full, verified write, so a partial upload just fails rather than leaving
 * a half-written slot as the next boot target. Bounded httpd_req_recv()
 * retries on transient timeouts (v1.5 lesson) so one dropped packet doesn't
 * abort a multi-hundred-KB upload. The actual brick-proofing is the
 * bootloader's rollback (sdkconfig's CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE +
 * main.c's esp_ota_mark_app_valid_cancel_rollback()): if this new image
 * never reaches that call, the next boot reverts to the current slot. */
/* Set for the duration of a POST /ota/upload. See web_server_ota_active(). */
static volatile bool s_upload_active = false;

static esp_err_t h_ota_upload(httpd_req_t *req)
{
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
        return ESP_OK;
    }
    if (req->content_len <= 0 || (size_t) req->content_len > part->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad or oversized upload");
        return ESP_OK;
    }

    esp_ota_handle_t ota = 0;
    s_upload_active = true;          /* cleared on every failure path below;
                                        the success path ends in esp_restart */
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
        s_upload_active = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
        return ESP_OK;
    }

    char buf[1024];
    int  remaining = req->content_len;
    bool ok = true;
    int  timeout_retries = 0;
    while (remaining > 0) {
        int got = httpd_req_recv(req, buf, MIN(remaining, (int) sizeof(buf)));
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT && ++timeout_retries < 5) continue;
            ok = false;
            break;
        }
        timeout_retries = 0;
        if (esp_ota_write(ota, buf, got) != ESP_OK) { ok = false; break; }
        remaining -= got;
    }

    if (!ok || esp_ota_end(ota) != ESP_OK) {
        s_upload_active = false;
        esp_ota_abort(ota);
        ESP_LOGE(TAG, "OTA upload failed");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA failed");
        return ESP_OK;
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        s_upload_active = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set boot partition failed");
        return ESP_OK;
    }

    httpd_resp_sendstr(req, "OK");
    ESP_LOGW(TAG, "OTA upload complete — rebooting into new image");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* ── OTA from a GitHub release URL (device-side HTTPS download) ──────────────
 * The browser can LIST releases (the GitHub API sends CORS *) but cannot
 * download the .bin (release-assets.githubusercontent.com sends no CORS
 * header), so the device fetches + flashes it itself over TLS. Repo-locked:
 * the URL must start with OTAU_URL_PREFIX, so this can only ever flash this
 * project's own signed releases, never an arbitrary binary. Runs in its own
 * task (TLS handshake + ~1.3 MB download takes many seconds); progress is
 * polled via GET. esp_https_ota does begin/write/verify/set-boot and inherits
 * the same rollback safety as /ota/upload. TLS buffers live in internal DRAM
 * (measured ~180 KB free, steady under load); dynamic buffers keep the peak
 * small (sdkconfig.defaults). */
#define OTAU_URL_PREFIX "https://github.com/SEspe/BirdBox/releases/download/"
typedef enum { OTAU_IDLE = 0, OTAU_RUNNING, OTAU_DONE, OTAU_FAILED } otau_state_t;
static volatile otau_state_t s_otau_state = OTAU_IDLE;

/* Declared in web_server.h; defined here because the state they read is
 * file-static. Deliberately TWO predicates rather than one "busy", because
 * night.c must treat them differently (FSD §14): interrupting an OTA can brick
 * a box, while ending a stream is something the live view already handles — it
 * reconnects when a stream ends, not only when it fails (v2.98). Collapsing
 * both into one veto meant a single forgotten browser tab silently disabled
 * night sleep for good, which is how this was found. */
bool web_server_streaming(void)  { return s_stream_clients > 0; }
/* Live-view stream sessions in use right now (0..STREAM_MAX_CLIENTS). Published
 * to Home Assistant as "Stream sessions active" (ha.c). */
int web_stream_clients(void)     { return s_stream_clients; }
/* True for BOTH ways firmware arrives. s_otau_state tracks only the from-URL
 * download; a plain POST /ota/upload never touched it, so everything that asks
 * "is an OTA in flight?" answered NO during the most common flash path. Night
 * sleep used this to avoid sleeping mid-write, and the WiFi scan and the
 * visit-log read used it to stay off a busy box — none of those guards fired
 * for an upload. A box could have powered its camera down, or entered DEEP
 * sleep, part-way through a firmware write. */
bool web_server_ota_active(void) { return s_otau_state == OTAU_RUNNING || s_upload_active; }
static volatile int s_otau_read = 0, s_otau_total = 0;
static char s_otau_msg[96] = "";
static char s_otau_url[300] = "";

static void otau_fail(const char *m)
{
    snprintf(s_otau_msg, sizeof(s_otau_msg), "%s", m);
    s_otau_state = OTAU_FAILED;
    ESP_LOGE(TAG, "OTA-from-URL failed: %s", m);
}

static void otau_task(void *arg)
{
    esp_http_client_config_t http_cfg = {
        .url               = s_otau_url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 20000,
        .keep_alive_enable = true,
        .buffer_size       = 2048,
        .buffer_size_tx    = 4096,   /* the signed redirect URL is ~900 chars */
    };
    esp_https_ota_config_t ota_cfg = { .http_config = &http_cfg };
    esp_https_ota_handle_t h = NULL;

    esp_err_t err = esp_https_ota_begin(&ota_cfg, &h);
    if (err != ESP_OK || h == NULL) { otau_fail("could not connect to GitHub"); vTaskDelete(NULL); return; }

    s_otau_total = esp_https_ota_get_image_size(h);
    do {
        err = esp_https_ota_perform(h);
        s_otau_read = esp_https_ota_get_image_len_read(h);
    } while (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS);

    if (err == ESP_OK && esp_https_ota_is_complete_data_received(h)) {
        err = esp_https_ota_finish(h);
        if (err == ESP_OK) {
            snprintf(s_otau_msg, sizeof(s_otau_msg), "downloaded %d KB — rebooting", s_otau_read / 1024);
            s_otau_state = OTAU_DONE;
            ESP_LOGW(TAG, "OTA-from-URL complete — rebooting into new image");
            vTaskDelay(pdMS_TO_TICKS(800));
            esp_restart();
        } else {
            otau_fail(err == ESP_ERR_OTA_VALIDATE_FAILED ? "image failed validation" : "flash finalize failed");
        }
    } else {
        esp_https_ota_abort(h);
        otau_fail("download interrupted");
    }
    vTaskDelete(NULL);
}

static bool otau_url_allowed(const char *u)
{
    return strncmp(u, OTAU_URL_PREFIX, strlen(OTAU_URL_PREFIX)) == 0 &&
           !strstr(u, "..") && !strchr(u, ' ') && strlen(u) < sizeof(s_otau_url);
}

/* POST /ota/from-url — body is the release asset URL (repo-locked). Starts the
 * background download+flash; poll GET /ota/from-url for progress. */
static esp_err_t h_ota_from_url(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    if (s_otau_state == OTAU_RUNNING) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"an update is already running\"}");
        return ESP_OK;
    }
    char url[300] = {0};
    int rlen = MIN(req->content_len, (int) sizeof(url) - 1);
    int got = 0;
    while (got < rlen) {
        int r = httpd_req_recv(req, url + got, rlen - got);
        if (r <= 0) break;
        got += r;
    }
    char *u = url;
    if (strncmp(u, "url=", 4) == 0) { u += 4; url_decode(u); }   /* accept raw url or url=... */
    for (int i = (int) strlen(u) - 1; i >= 0 && (u[i] == '\n' || u[i] == '\r' || u[i] == ' '); i--)
        u[i] = 0;

    if (!otau_url_allowed(u)) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"url must be a SEspe/BirdBox release asset\"}");
        return ESP_OK;
    }
    snprintf(s_otau_url, sizeof(s_otau_url), "%s", u);
    s_otau_read = 0; s_otau_total = 0; s_otau_msg[0] = 0;
    s_otau_state = OTAU_RUNNING;
    if (xTaskCreate(otau_task, "otau", 10240, NULL, 5, NULL) != pdPASS) {
        s_otau_state = OTAU_IDLE;
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no memory for update task\"}");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "OTA-from-URL started: %s", s_otau_url);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* GET /ota/from-url — progress of the running/last download. */
static esp_err_t h_ota_from_url_status(httpd_req_t *req)
{
    const char *st = s_otau_state == OTAU_RUNNING ? "running" :
                     s_otau_state == OTAU_DONE    ? "done" :
                     s_otau_state == OTAU_FAILED  ? "failed" : "idle";
    char buf[192];
    int n = snprintf(buf, sizeof(buf),
        "{\"state\":\"%s\",\"read\":%d,\"total\":%d,\"msg\":\"%s\"}",
        st, s_otau_read, s_otau_total, s_otau_msg);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* Localize one raw model label ("Scientific name (Common Name)") to the
 * current display language. The classifier only splits the *winning* label
 * into species/latin; the top-3 arrive as raw English strings, so parse the
 * "Latin (Common)" shape here and run it through the same localizer, else the
 * top-3 breakdown ignores the language setting. */
static void classify_localize_label(const char *raw, char *out, size_t outsz)
{
    const char *op = strstr(raw, " (");
    const char *cp = op ? strrchr(raw, ')') : NULL;
    if (op && cp && cp > op + 2) {
        char latin[64], common[64];
        size_t ll = (size_t) (op - raw);
        if (ll >= sizeof(latin)) ll = sizeof(latin) - 1;
        memcpy(latin, raw, ll);
        latin[ll] = '\0';
        size_t cl = (size_t) (cp - (op + 2));
        if (cl >= sizeof(common)) cl = sizeof(common) - 1;
        memcpy(common, op + 2, cl);
        common[cl] = '\0';
        species_localize(common, latin, g_settings.lang, out, outsz);
    } else {
        snprintf(out, outsz, "%s", raw);   /* no parseable binomial */
    }
}

/* Shared JSON reply for the classify endpoints: localized species name plus
 * the top-3 labels (localized to the display language) / percentages / timing. */
/* `saved`: the gallery identify path persisted this result as the row's
 * confirmed label (§3.4/v1.58) — the UI flips the thumbnail badge to confirmed.
 * Always false for the posted-image classify (no visit row to write). */
static esp_err_t classify_send_json(httpd_req_t *req, const classify_result_t *r,
                                    bool saved)
{
    char species[80];
    species_localize(r->species, r->latin, g_settings.lang, species, sizeof(species));

    char l0[96], l1[96], l2[96];
    classify_localize_label(r->top_label[0], l0, sizeof(l0));
    classify_localize_label(r->top_label[1], l1, sizeof(l1));
    classify_localize_label(r->top_label[2], l2, sizeof(l2));

    /* latin + common (the English canonical) are emitted too so the Gallery can
     * seed the 📋 copy-last fast-path from a confident cloud/model identify —
     * they're what /api/relabel needs (l/c), which the localized `species`
     * display name can't supply. Both are already CSV/JSON-scrubbed at the
     * classifier boundary. Empty latin ⇒ "no bird"/"Unidentified", so the client
     * only seeds copy-last when latin is present. */
    char buf[912];
    snprintf(buf, sizeof(buf),
        "{\"species\":\"%s\",\"latin\":\"%s\",\"common\":\"%s\","
        "\"confidence\":%u,\"durationMs\":%ld,\"saved\":%s,\"top3\":["
        "{\"label\":\"%s\",\"pct\":%u},{\"label\":\"%s\",\"pct\":%u},"
        "{\"label\":\"%s\",\"pct\":%u}]}",
        species, r->latin, r->species,
        r->confidence_pct, (long) r->duration_ms, saved ? "true" : "false",
        l0, r->top_pct[0], l1, r->top_pct[1], l2, r->top_pct[2]);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* Species-ID requests are offloaded to a worker task (see ident_dispatch, just
 * below the shared identify helpers) so a slow on-device inference or Claude
 * round-trip can never freeze the single httpd task (FSD v1.97). */
typedef enum {
    IDENT_MODEL_POST,    /* POST /api/classify      — inference on a posted JPEG */
    IDENT_MODEL_FILE,    /* GET  /api/classify-file — inference on an SD JPEG */
    IDENT_CLOUD_FILE,    /* GET  /api/cloud-file    — cloud round-trip on an SD JPEG */
    IDENT_CLOUD_TEST,    /* GET  /api/cloud-test    — reachability/key probe */
    IDENT_INAT_TEST,     /* GET  /api/inat-test     — iNat token/reachability probe */
    IDENT_INAT_REFRESH,  /* POST /api/inat-refresh  — mint a fresh JWT from the session cookie */
    IDENT_INAT_LOGIN,    /* POST /api/inat-login    — log in with username/password, then mint a JWT */
    IDENT_INAT_FILE,     /* GET  /api/id-primary    — iNat CV round-trip on an SD JPEG */
    IDENT_INAT_FILE_DBG, /* GET  /api/id-frame-debug — iNat CV round-trip, READ-ONLY (never saves) */
    IDENT_INAT_FILE_DBG_CROP, /* GET /api/id-frame-debug?crop=1 — same, but on a native-res ROI crop */
} ident_kind_t;
static esp_err_t ident_dispatch(httpd_req_t *req, ident_kind_t kind,
                                cloud_provider_t provider,
                                const char *date, const char *file,
                                uint8_t *body, size_t body_len);

/* POST /api/classify — classify a posted JPEG right now (FSD §3.2/§6). Lets
 * users sanity-check their model without waiting for a bird, and is how the
 * classifier is verified end-to-end. The body is received here (network-bound,
 * ~1 s) then handed to the identify worker for the slow decode + inference, so
 * the httpd task isn't held for the inference. */
/* Biggest image any identify path will LOAD, not the biggest it will upload.
 * This used to be 300 KB to match the providers' upload caps, which meant a 5 MP
 * OV5640 frame (~450 KB at quality 8) was rejected here before a classifier ever
 * saw it. The providers now downscale anything over their own cap (cu_fit_jpeg),
 * so the only job left for this bound is keeping a bogus Content-Length from
 * asking for an absurd PSRAM buffer. (v2.84) */
#define CLASSIFY_MAX_BODY (2 * 1024 * 1024)
static esp_err_t h_classify_run(httpd_req_t *req)
{
    if (!classify_available()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"no classifier (no model on SD?)\"}");
        return ESP_OK;
    }
    if (req->content_len <= 0 || req->content_len > CLASSIFY_MAX_BODY) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad or oversized JPEG");
        return ESP_OK;
    }
    int total = req->content_len;
    uint8_t *body = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }
    int remaining = total, timeout_retries = 0;
    bool ok = true;
    while (remaining > 0) {
        int got = httpd_req_recv(req, (char *) body + (total - remaining), remaining);
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT && ++timeout_retries < 5) continue;
            ok = false;
            break;
        }
        timeout_retries = 0;
        remaining -= got;
    }
    if (!ok) {
        free(body);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv failed");
        return ESP_OK;
    }
    return ident_dispatch(req, IDENT_MODEL_POST, CLOUD_OFF, NULL, NULL, body, total);
}

/* Query parse + path validation shared by the Gallery's two identify
 * endpoints. Rejects anything that could escape /captures/<day>/. */
static bool idfile_params(httpd_req_t *req, char *date, size_t dsz,
                          char *file, size_t fsz)
{
    char query[128] = {0};
    date[0] = file[0] = '\0';
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "date", date, dsz);
    httpd_query_key_value(query, "f", file, fsz);
    url_decode(date);
    url_decode(file);
    return date[0] && file[0] &&
           !strstr(date, "..") && !strchr(date, '/') && !strchr(date, '\\') &&
           !strstr(file, "..") && !strchr(file, '/') && !strchr(file, '\\');
}

/* Look up a saved frame's motion box from the per-day frame-ROI sidecar
 * (/log/frameroi-DATE.csv, "file,x0-y0-x1-y1" per line, §3.4). Used by the crop
 * debug path to centre the crop on the real detection box. False if not found. */
static bool frame_roi_lookup(const char *date, const char *file, roi_t *out)
{
    char path[80];
    snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/log/frameroi-%.10s.csv", date);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[128];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char *comma = strchr(line, ',');
        if (!comma) continue;
        *comma = '\0';
        if (strcmp(line, file) == 0) {
            float a, b, c, d;
            if (sscanf(comma + 1, "%f-%f-%f-%f", &a, &b, &c, &d) == 4) {
                out->x0 = a; out->y0 = b; out->x1 = c; out->y1 = d;
                found = !roi_is_empty(*out);
            }
            break;
        }
    }
    fclose(f);
    return found;
}

/* Persist an identify result as the row's confirmed label (§3.4/v1.58), the
 * same write the ✎ relabel button makes, so it feeds the retrain export
 * (v1.57). A non-empty latin means a real species was decided above the
 * threshold; an under-threshold "Unidentified"/"no bird" answer has an empty
 * latin and writes nothing, so an inconclusive identify never wipes a good
 * row. Shared by the on-device and Claude identify endpoints. */
static bool idfile_save(const char *date, const char *file,
                        const classify_result_t *r, const char *who)
{
    if (!r->latin[0]) return false;
    if (storage_relabel(date, file, r->species, r->latin) != ESP_OK) return false;
    ESP_LOGI(TAG, "%s identify saved %s/%s -> %s", who, date, file, r->species);
    return true;
}

/* ── Async species-ID offload (FSD v1.97) ──────────────────────────────────
 * esp_http_server serves every socket from ONE task, so a handler that ran an
 * on-device inference (~11-20 s) or a Claude round-trip (~1-5 s) inline froze
 * the entire UI for that whole time — a 639-byte /api/status stalled exactly as
 * long as the identify ran (measured). Mirror the /stream fix: duplicate the
 * request, hand it to a worker task, and return so the httpd task goes straight
 * back to serving other sockets.
 *
 * The worker runs BELOW httpd's priority (identify=4 < httpd=5), so even a
 * CPU-bound TFLM inference can't starve request handling. Single-flight: one
 * identify at a time — TFLM callers already serialize on classify.c's run
 * mutex, and the Gallery's per-tile buttons disable themselves in flight and
 * fire one image at a time, so a second concurrent identify is never the fast
 * path. A collision gets 503 {"error":...} (the tile prints it) rather than
 * oversubscribing PSRAM (JPEG buffer + 5.5 MB arena + TLS) and stalling worse. */
typedef struct {
    httpd_req_t *req;         /* async copy — owns the socket until complete */
    ident_kind_t kind;
    cloud_provider_t provider;/* IDENT_CLOUD_*: which cloud provider to call */
    char     date[24];
    char     file[80];
    uint8_t *body;            /* IDENT_MODEL_POST: received JPEG (PSRAM); else NULL */
    size_t   body_len;
} ident_job_t;

static volatile bool s_ident_busy = false;

static void ident_task(void *arg)
{
    ident_job_t *j = (ident_job_t *) arg;
    httpd_req_t *req = j->req;
    classify_result_t r;

    switch (j->kind) {
    case IDENT_MODEL_POST:
        if (classify_run_sync(j->body, j->body_len, &r) != ESP_OK)
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "classification failed");
        else
            classify_send_json(req, &r, false);   /* posted image → no row to save */
        break;

    case IDENT_MODEL_FILE: {
        char path[192];
        storage_capture_resolve(j->date, j->file, path, sizeof(path));
        FILE *f = fopen(path, "rb");
        long sz = 0;
        if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); }
        if (!f) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        } else if (sz <= 0 || sz > CLASSIFY_MAX_BODY) {
            fclose(f);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad or oversized JPEG");
        } else {
            uint8_t *body = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            size_t rd = body ? fread(body, 1, sz, f) : 0;
            fclose(f);
            if (!body)
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
            else if (rd != (size_t) sz)
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "read failed");
            else if (classify_run_sync(body, sz, &r) != ESP_OK)
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "classification failed");
            else
                classify_send_json(req, &r, idfile_save(j->date, j->file, &r, "model"));
            free(body);
        }
        break;
    }

    case IDENT_CLOUD_FILE: {
        char path[192];
        storage_capture_resolve(j->date, j->file, path, sizeof(path));
        if (cloud_classify_file(j->provider, path, &r) != ESP_OK) {
            /* Surface the provider's own words (bad key, quota, safety block) —
             * the Gallery prints this straight into the tile. */
            char e[320], msg[288];   /* wide: Gemini's 400 detail is long (v2.63) */
            json_escape(msg, sizeof(msg), cloud_last_error(j->provider));
            snprintf(e, sizeof(e), "{\"error\":\"%s\"}", msg);
            httpd_resp_set_status(req, "502 Bad Gateway");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, e);
        } else {
            classify_send_json(req, &r,
                idfile_save(j->date, j->file, &r, cloud_source_tag(j->provider)));
        }
        break;
    }

    case IDENT_INAT_FILE: {
        char path[192];
        storage_capture_resolve(j->date, j->file, path, sizeof(path));
        if (inat_classify_file(path, &r) != ESP_OK) {
            char e[128], msg[96];
            json_escape(msg, sizeof(msg), inat_last_error());
            snprintf(e, sizeof(e), "{\"error\":\"%s\"}", msg);
            httpd_resp_set_status(req, "502 Bad Gateway");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, e);
        } else {
            /* classify_send_json emits latin+common, so a confident iNat ID here
             * also seeds the Gallery's 📋 copy-last (idRun, §3.4/v2.17). */
            classify_send_json(req, &r, idfile_save(j->date, j->file, &r, "inatcv"));
        }
        break;
    }

    case IDENT_INAT_FILE_DBG: {
        /* Read-only reclassify (debug): identical iNat round-trip to id-primary,
         * but it NEVER writes the visit log — no relabel, no confirm, no state
         * change. Lets an event be re-scored to inspect the per-frame result
         * (and top-3 candidate spread, e.g. Pica pica vs the geo-wrong Pica
         * hudsonia) without touching ground truth. `saved` is always false. */
        char path[192];
        storage_capture_resolve(j->date, j->file, path, sizeof(path));
        if (inat_classify_file(path, &r) != ESP_OK) {
            char e[128], msg[96];
            json_escape(msg, sizeof(msg), inat_last_error());
            snprintf(e, sizeof(e), "{\"error\":\"%s\"}", msg);
            httpd_resp_set_status(req, "502 Bad Gateway");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, e);
        } else {
            classify_send_json(req, &r, false);   /* read-only: never saved */
        }
        break;
    }

    case IDENT_INAT_FILE_DBG_CROP: {
        /* Read-only A/B (v2.30): re-score iNat on a native-res crop centred on the
         * frame's logged motion box, to test whether a subject-filling crop beats
         * the whole frame on small/off-centre birds. Never saves. */
        roi_t roi;
        if (!frame_roi_lookup(j->date, j->file, &roi)) {
            httpd_resp_set_status(req, "404 Not Found");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"error\":\"no ROI logged for this frame\"}");
            break;
        }
        char path[192];
        storage_capture_resolve(j->date, j->file, path, sizeof(path));
        FILE *f = fopen(path, "rb");
        long sz = 0;
        if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); }
        if (!f) { httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found"); break; }
        uint8_t *buf = (sz > 0 && sz <= CLASSIFY_MAX_BODY)
                     ? heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
        size_t rd = buf ? fread(buf, 1, sz, f) : 0;
        fclose(f);
        if (!buf || rd != (size_t) sz) {
            free(buf);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "read failed");
            break;
        }
        uint8_t *cj = NULL; size_t cl = 0;
        esp_err_t ce = classify_crop_jpeg(buf, sz, roi, &cj, &cl);
        free(buf);
        if (ce != ESP_OK || !cj) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "crop failed");
            break;
        }
        esp_err_t ie = inat_classify_jpeg(cj, cl, &r);
        free(cj);
        if (ie != ESP_OK) {
            char e[128], msg[96];
            json_escape(msg, sizeof(msg), inat_last_error());
            snprintf(e, sizeof(e), "{\"error\":\"%s\"}", msg);
            httpd_resp_set_status(req, "502 Bad Gateway");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, e);
        } else {
            classify_send_json(req, &r, false);   /* read-only: never saved */
        }
        break;
    }

    case IDENT_CLOUD_TEST: {
        /* Roomy: the TLS verdict carries an mbedTLS code, the cert-verify flags
         * and the with/without-verification comparison; a clipped one loses
         * exactly the part that says which failure it was. */
        char verdict[288] = "";
        esp_err_t err = cloud_test(j->provider, verdict, sizeof(verdict));
        char msg[384], buf[440];
        json_escape(msg, sizeof(msg), verdict);
        snprintf(buf, sizeof(buf), "{\"ok\":%s,\"msg\":\"%s\"}",
                 err == ESP_OK ? "true" : "false", msg);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, buf);
        break;
    }

    case IDENT_INAT_TEST: {
        char verdict[288] = "";
        esp_err_t err = inat_test(verdict, sizeof(verdict));
        char msg[384], buf[440];
        json_escape(msg, sizeof(msg), verdict);
        snprintf(buf, sizeof(buf), "{\"ok\":%s,\"msg\":\"%s\"}",
                 err == ESP_OK ? "true" : "false", msg);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, buf);
        break;
    }

    case IDENT_INAT_LOGIN: {
        char verdict[224] = "";
        esp_err_t err = inat_login(verdict, sizeof(verdict));
        char msg[288], buf[352];
        json_escape(msg, sizeof(msg), verdict);
        snprintf(buf, sizeof(buf), "{\"ok\":%s,\"msg\":\"%s\"}",
                 err == ESP_OK ? "true" : "false", msg);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, buf);
        break;
    }

    case IDENT_INAT_REFRESH: {
        char verdict[224] = "";
        esp_err_t err = inat_refresh_jwt(verdict, sizeof(verdict));
        char msg[288], buf[352];
        json_escape(msg, sizeof(msg), verdict);
        snprintf(buf, sizeof(buf), "{\"ok\":%s,\"msg\":\"%s\"}",
                 err == ESP_OK ? "true" : "false", msg);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, buf);
        break;
    }
    }

    httpd_req_async_handler_complete(req);   /* release the socket */
    free(j->body);
    free(j);
    s_ident_busy = false;
    vTaskDelete(NULL);
}

/* Validate-then-offload front end shared by all four species-ID endpoints.
 * Takes ownership of `body` (freed here on any early bail, else by the worker).
 * Only the single httpd task ever calls this, so the s_ident_busy check/set is
 * race-free against itself; the worker is the only other writer and only ever
 * clears it. */
static esp_err_t ident_dispatch(httpd_req_t *req, ident_kind_t kind,
                                cloud_provider_t provider,
                                const char *date, const char *file,
                                uint8_t *body, size_t body_len)
{
    if (s_ident_busy) {
        free(body);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"identify busy \\u2014 one at a time\"}");
        return ESP_OK;
    }
    ident_job_t *j = calloc(1, sizeof(*j));
    if (!j) {
        free(body);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }
    j->kind = kind;
    j->provider = provider;
    j->body = body;
    j->body_len = body_len;
    if (date) strlcpy(j->date, date, sizeof(j->date));
    if (file) strlcpy(j->file, file, sizeof(j->file));

    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        free(body);
        free(j);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "async begin failed");
        return ESP_OK;
    }
    j->req = copy;
    s_ident_busy = true;
    if (xTaskCreate(ident_task, "identify", 16384, j, 4, NULL) != pdPASS) {
        s_ident_busy = false;
        httpd_req_async_handler_complete(copy);
        free(body);
        free(j);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory for identify task");
        return ESP_OK;
    }
    return ESP_OK;
}

/* Read a ?p=1|2 provider selector from the query string, defaulting to the
 * given fallback when absent/invalid. Lets the Settings Test button probe a
 * specific provider's key regardless of which one is currently active. */
static cloud_provider_t cloud_provider_param(httpd_req_t *req, cloud_provider_t fallback)
{
    char q[24];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return fallback;
    char v[4];
    if (httpd_query_key_value(q, "p", v, sizeof(v)) != ESP_OK) return fallback;
    if (v[0] == '1') return CLOUD_CLAUDE;
    if (v[0] == '2') return CLOUD_GEMINI;
    return fallback;
}

/* GET /api/cloud-test?p=<1|2> — check reachability + the stored key for a cloud
 * provider without spending tokens (FSD §3.2.3/§6). A deployed box has no serial
 * console, so this is the only way to tell a rejected key from a blocked
 * network. Runs in the identify worker (~1-3 s), so it doesn't hold the httpd
 * task. `p` selects the provider (default: the active one). */
static esp_err_t h_cloud_test(httpd_req_t *req)
{
    cloud_provider_t p = cloud_provider_param(req, cloud_active());
    if (p == CLOUD_OFF) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"pick a provider first\"}");
        return ESP_OK;
    }
    return ident_dispatch(req, IDENT_CLOUD_TEST, p, NULL, NULL, NULL, 0);
}

/* GET /api/inat-test — validate the stored iNaturalist JWT against the free
 * /v1/users/me endpoint (no CV call). A 401 means the ~24 h token expired. Runs
 * in the identify worker so it doesn't hold the httpd task. */
static esp_err_t h_inat_test(httpd_req_t *req)
{
    return ident_dispatch(req, IDENT_INAT_TEST, CLOUD_OFF, NULL, NULL, NULL, 0);
}

/* POST /api/inat-refresh — mint a fresh 24 h JWT from the stored session cookie
 * (v2.36). Offloaded to the identify worker so the ~1-2 s round-trip doesn't
 * block the httpd task, same as the token test. */
static esp_err_t h_inat_refresh(httpd_req_t *req)
{
    return ident_dispatch(req, IDENT_INAT_REFRESH, CLOUD_OFF, NULL, NULL, NULL, 0);
}

/* GET /api/heapdbg — internal-DRAM forensics for the slow leak that kills TLS
 * after ~6 h (§7). /api/sysinfo only reports free bytes and the largest block,
 * which cannot separate a leak from fragmentation. This adds the deciding
 * numbers: `allocBlocks` counts live allocations, so a steady climb IS the leak
 * (and blocks-per-event says how many each event leaks), while allocBlocks flat
 * with largestFree falling means fragmentation instead. `tasks` tests the
 * task-stack theory — FreeRTOS stacks come out of internal DRAM, so a task that
 * never exits shows here (count only; per-task names need
 * CONFIG_FREERTOS_USE_TRACE_FACILITY, which is off). Read-only. */
/* Internal-DRAM block count — the metric that exposes this leak. Free BYTES
 * barely move (the leaked blocks are ~35 B each), so only the count shows it. */
static unsigned dbg_blocks(void)
{
    multi_heap_info_t h = {0};
    heap_caps_get_info(&h, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return (unsigned) h.allocated_blocks;
}

#if CONFIG_HEAP_TRACING
/* GET /api/heaptrace?a=start|stop|dump — standalone heap tracing in LEAKS mode
 * (v2.50). `start` records every allocation with its call stack and DROPS the
 * record when it is freed, so whatever remains after a stop is exactly what
 * leaked. `dump` returns those survivors as JSON — size plus the caller PCs,
 * which resolve to function names off-device with:
 *     xtensa-esp32s3-elf-addr2line -pfiaC -e build/BirdBox.elf <pc> ...
 * 128 records is ample: the hunt is a handful of HTTPS calls, not a whole run.
 * Tracing costs time on every malloc, so it is opt-in and left off. */
#define TRACE_RECORDS 128
static heap_trace_record_t s_trace[TRACE_RECORDS];
static bool s_trace_ready = false;

static esp_err_t h_heaptrace(httpd_req_t *req)
{
    char q[48] = {0}, a[12] = {0};
    httpd_req_get_url_query_str(req, q, sizeof(q));
    httpd_query_key_value(q, "a", a, sizeof(a));

    if (strcmp(a, "start") == 0) {
        if (!s_trace_ready) {
            if (heap_trace_init_standalone(s_trace, TRACE_RECORDS) != ESP_OK) {
                httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"trace init failed\"}");
                return ESP_OK;
            }
            s_trace_ready = true;
        }
        esp_err_t e = heap_trace_start(HEAP_TRACE_LEAKS);
        char b[64];
        snprintf(b, sizeof(b), "{\"ok\":%s,\"mode\":\"leaks\"}", e == ESP_OK ? "true" : "false");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, b);
        return ESP_OK;
    }
    if (strcmp(a, "stop") == 0) {
        esp_err_t e = heap_trace_stop();
        char b[80];
        snprintf(b, sizeof(b), "{\"ok\":%s,\"live\":%u}",
                 e == ESP_OK ? "true" : "false", (unsigned) heap_trace_get_count());
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, b);
        return ESP_OK;
    }
    if (strcmp(a, "dump") == 0) {
        size_t n = heap_trace_get_count();
        httpd_resp_set_type(req, "application/json");
        char b[224];
        snprintf(b, sizeof(b), "{\"live\":%u,\"records\":[", (unsigned) n);
        httpd_resp_send_chunk(req, b, strlen(b));
        bool first = true;
        for (size_t i = 0; i < n; i++) {
            heap_trace_record_t r;
            if (heap_trace_get(i, &r) != ESP_OK) continue;
            int o = snprintf(b, sizeof(b), "%s{\"size\":%u,\"addr\":\"0x%08x\",\"pc\":[",
                             first ? "" : ",", (unsigned) r.size, (unsigned) (uintptr_t) r.address);
            first = false;
            for (int k = 0; k < CONFIG_HEAP_TRACING_STACK_DEPTH; k++) {
                if (!r.alloced_by[k]) break;
                o += snprintf(b + o, sizeof(b) - o, "%s\"0x%08x\"", k ? "," : "",
                              (unsigned) (uintptr_t) r.alloced_by[k]);
            }
            o += snprintf(b + o, sizeof(b) - o, "]}");
            httpd_resp_send_chunk(req, b, o);
        }
        httpd_resp_send_chunk(req, "]}", 2);
        httpd_resp_send_chunk(req, NULL, 0);
        return ESP_OK;
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "a=start|stop|dump");
    return ESP_OK;
}

#endif /* CONFIG_HEAP_TRACING */

/* GET /api/heapdbg?probe=1 — run ONE outbound HTTPS request stage by stage and
 * report the live block count after each, so the leak is attributed to a
 * specific call instead of guessed at. Stages: init, set_header x4, open,
 * fetch+read, close, cleanup. A well-behaved client returns to `b0` at the end;
 * whatever the residual is, and wherever it first appears, is the bug. */
static void tls_probe(char *out, size_t osz)
{
    unsigned b0 = dbg_blocks();
    esp_http_client_config_t cfg = {
        .url               = "https://api.inaturalist.org/v1/users/me",
        .method            = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 15000,
        .buffer_size       = 2048,
        .buffer_size_tx    = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    unsigned b1 = dbg_blocks();
    if (!c) { snprintf(out, osz, "\"probe\":\"init failed\""); return; }
    esp_http_client_set_header(c, "User-Agent", "BirdBox-probe");
    esp_http_client_set_header(c, "Accept", "application/json");
    esp_http_client_set_header(c, "X-Probe-A", "1");
    esp_http_client_set_header(c, "X-Probe-B", "2");
    unsigned b2 = dbg_blocks();
    esp_err_t e = esp_http_client_open(c, 0);
    unsigned b3 = dbg_blocks();
    int status = 0;
    if (e == ESP_OK) {
        esp_http_client_fetch_headers(c);
        char sink[256];
        while (esp_http_client_read(c, sink, sizeof(sink)) > 0) { }
        status = esp_http_client_get_status_code(c);
    }
    unsigned b4 = dbg_blocks();
    esp_http_client_close(c);
    unsigned b5 = dbg_blocks();
    esp_http_client_cleanup(c);
    unsigned b6 = dbg_blocks();
    snprintf(out, osz,
             "\"probe\":{\"open\":\"%s\",\"status\":%d,"
             "\"b0_start\":%u,\"b1_init\":%u,\"b2_headers\":%u,\"b3_open\":%u,"
             "\"b4_read\":%u,\"b5_close\":%u,\"b6_cleanup\":%u,\"residual\":%d}",
             esp_err_to_name(e), status, b0, b1, b2, b3, b4, b5, b6,
             (int) b6 - (int) b0);
}

static esp_err_t h_heapdbg(httpd_req_t *req)
{
    multi_heap_info_t in = {0}, ps = {0};
    heap_caps_get_info(&in, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    heap_caps_get_info(&ps, MALLOC_CAP_SPIRAM  | MALLOC_CAP_8BIT);
    char buf[900];   /* base JSON ~300 B; ?probe=1 appends ~300 B more */
    int n = snprintf(buf, sizeof(buf),
        "{\"uptime\":%lu,\"tasks\":%u,"
        "\"int\":{\"free\":%u,\"alloc\":%u,\"largestFree\":%u,\"minFree\":%u,"
        "\"allocBlocks\":%u,\"freeBlocks\":%u,\"totalBlocks\":%u},"
        "\"psram\":{\"free\":%u,\"largestFree\":%u,\"allocBlocks\":%u},"
        "\"events\":%lu}",
        (unsigned long) (esp_timer_get_time() / 1000000),
        (unsigned) uxTaskGetNumberOfTasks(),
        (unsigned) in.total_free_bytes, (unsigned) in.total_allocated_bytes,
        (unsigned) in.largest_free_block, (unsigned) in.minimum_free_bytes,
        (unsigned) in.allocated_blocks, (unsigned) in.free_blocks,
        (unsigned) in.total_blocks,
        (unsigned) ps.total_free_bytes, (unsigned) ps.largest_free_block,
        (unsigned) ps.allocated_blocks,
        (unsigned long) capture_event_count());

    /* ?probe=1 appends a staged HTTPS run (several seconds — it goes to the
     * network, so it is opt-in and never part of a plain heapdbg poll). */
    char q[48] = {0}, pv[8] = {0};
    httpd_req_get_url_query_str(req, q, sizeof(q));
    if (httpd_query_key_value(q, "probe", pv, sizeof(pv)) == ESP_OK && pv[0] == '1' &&
        n > 0 && n < (int) sizeof(buf) - 320) {
        char pr[300] = "";
        tls_probe(pr, sizeof(pr));
        n--;                                   /* drop the closing brace */
        n += snprintf(buf + n, sizeof(buf) - n, ",%s}", pr);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* GET /api/frameroi?date=<day>&f=<file> — report the motion box the frame-ROI
 * sidecar holds for one frame, resolved through the SAME storage_frameroi_*
 * helpers the recheck path uses (v2.47). Read-only diagnostic: it answers "does
 * recheck actually get an ROI for this frame?" without a serial console. */
static esp_err_t h_frameroi(httpd_req_t *req)
{
    char date[16] = "", file[80] = "";
    if (!idfile_params(req, date, sizeof(date), file, sizeof(file))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad args");
        return ESP_OK;
    }
    char *buf = storage_frameroi_load(date);
    char roi[24] = "";
    bool found = buf && storage_frameroi_find(buf, file, roi, sizeof(roi));
    char out[160];
    snprintf(out, sizeof(out), "{\"sidecar\":%s,\"found\":%s,\"roi\":\"%s\"}",
             buf ? "true" : "false", found ? "true" : "false", roi);
    free(buf);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

/* POST /api/inat-login — log in with the stored username/password and mint a JWT
 * (v2.43). Two round-trips to inaturalist.org, so it goes to the identify worker
 * like the refresh above. Credentials come from Settings, never from this body. */
static esp_err_t h_inat_login(httpd_req_t *req)
{
    return ident_dispatch(req, IDENT_INAT_LOGIN, CLOUD_OFF, NULL, NULL, NULL, 0);
}

/* GET /api/cloud-file?date=<day>&f=<file> — identify one saved photo with the
 * cloud (FSD §3.2.3/§6). The Gallery's ✨ button: the point is the §3.2.2
 * retrain loop, where confirming a strong cloud label with one click beats
 * typing a species name per image. Uses the active provider, or — if none is
 * selected — whichever one has a key (cloud_for_manual), so the button works
 * with the live path off. Independent of the provider selector otherwise.
 *
 * Offloaded to the identify worker for the round-trip (~1-5 s) so the httpd
 * task isn't held — see ident_dispatch. */
static esp_err_t h_cloud_file(httpd_req_t *req)
{
    cloud_provider_t p = cloud_for_manual();
    if (p == CLOUD_OFF) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req,
            "{\"error\":\"no cloud API key (Settings \\u2192 Cloud Identification)\"}");
        return ESP_OK;
    }
    if (!storage_sd_present()) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no SD card");
        return ESP_OK;
    }
    char date[24] = {0}, file[80] = {0};
    if (!idfile_params(req, date, sizeof(date), file, sizeof(file))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_OK;
    }
    return ident_dispatch(req, IDENT_CLOUD_FILE, p, date, file, NULL, 0);
}

/* GET /api/classify-file?date=<day>&f=<file> — classify a JPEG already on the
 * SD card (FSD §3.2/§6). Lets the Gallery re-run species ID on a saved photo
 * without re-uploading it over WiFi: the device reads the file itself. The read
 * + decode + inference (~seconds) run in the identify worker, so the httpd task
 * isn't held — see ident_dispatch. */
static esp_err_t h_classify_file(httpd_req_t *req)
{
    if (!classify_available()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"no classifier (no model on SD?)\"}");
        return ESP_OK;
    }
    if (!storage_sd_present()) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no SD card");
        return ESP_OK;
    }
    char date[24] = {0}, file[80] = {0};
    if (!idfile_params(req, date, sizeof(date), file, sizeof(file))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_OK;
    }
    return ident_dispatch(req, IDENT_MODEL_FILE, CLOUD_OFF, date, file, NULL, 0);
}

/* GET /api/id-primary?date=<day>&f=<file> — identify a saved photo with the
 * PRIMARY classifier: iNaturalist online CV when enabled (Settings), else the
 * on-device model. This is the Gallery's 🔍 button, so a manual "identify" uses
 * the same engine that leads the live cascade. A confident result feeds the
 * copy-last fast-path (classify_send_json emits latin+common → idRun). */
static esp_err_t h_id_primary(httpd_req_t *req)
{
    if (!storage_sd_present()) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no SD card");
        return ESP_OK;
    }
    char date[24] = {0}, file[80] = {0};
    if (!idfile_params(req, date, sizeof(date), file, sizeof(file))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_OK;
    }
    if (inat_cv_enabled())
        return ident_dispatch(req, IDENT_INAT_FILE, CLOUD_OFF, date, file, NULL, 0);
    if (!classify_available()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req,
            "{\"error\":\"no classifier (no model on SD, and iNaturalist off)\"}");
        return ESP_OK;
    }
    return ident_dispatch(req, IDENT_MODEL_FILE, CLOUD_OFF, date, file, NULL, 0);
}

/* GET /api/id-frame-debug?date=<day>&f=<file> — re-run iNaturalist CV on a saved
 * frame and return the result WITHOUT saving it (no relabel/confirm/state change).
 * Purely for debugging: redo an "unclassified" or geo-wrong event to inspect what
 * iNat says per frame (species + top-3 candidates) without mutating ground truth.
 * Requires iNat online to be enabled (there is no read-only debug for the other
 * tiers — cloud costs money, the model has /api/classify-file). */
static esp_err_t h_id_frame_debug(httpd_req_t *req)
{
    if (!storage_sd_present()) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no SD card");
        return ESP_OK;
    }
    if (!inat_cv_enabled()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"iNaturalist online is off\"}");
        return ESP_OK;
    }
    char date[24] = {0}, file[80] = {0};
    if (!idfile_params(req, date, sizeof(date), file, sizeof(file))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_OK;
    }
    char q[160] = {0}, crop[4] = {0};
    httpd_req_get_url_query_str(req, q, sizeof(q));
    httpd_query_key_value(q, "crop", crop, sizeof(crop));
    ident_kind_t kind = (crop[0] == '1') ? IDENT_INAT_FILE_DBG_CROP : IDENT_INAT_FILE_DBG;
    return ident_dispatch(req, kind, CLOUD_OFF, date, file, NULL, 0);
}

/* `POST /model/upload` and `POST /model/delete` lived here: they put .tflite /
 * label files onto /sd/model so a region model could be swapped without pulling
 * the card. Removed in v2.90 — the on-device model went in 0.74.0, nothing has
 * read /sd/model since, and neither route ever had a UI caller. That also gives
 * the route table back two slots under the max_uri_handlers cap. */

/* Pins already spoken for by the camera/SD/flash-PSRAM bus or fixed to a
 * boot-strapping/USB/UART role — off limits for the raw GPIO debug toggle
 * below, since driving one of these can wedge the camera, SD card or the
 * board itself rather than just (not) lighting an LED. */
static bool gpio_debug_reserved(int n)
{
    static const int reserved[] = {
        CAM_PIN_PWDN, CAM_PIN_RESET, CAM_PIN_XCLK, CAM_PIN_SIOD, CAM_PIN_SIOC,
        CAM_PIN_Y9, CAM_PIN_Y8, CAM_PIN_Y7, CAM_PIN_Y6, CAM_PIN_Y5, CAM_PIN_Y4,
        CAM_PIN_Y3, CAM_PIN_Y2, CAM_PIN_VSYNC, CAM_PIN_HREF, CAM_PIN_PCLK,
#ifdef SD_PIN_CLK
        SD_PIN_CLK, SD_PIN_CMD, SD_PIN_D0,
#endif
        SD_PIN_CS,
        0, 3, 19, 20, 43, 44, 45, 46,      /* strapping / USB-JTAG / UART0 console */
        26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37,   /* octal flash+PSRAM bus */
    };
    for (unsigned i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++)
        if (reserved[i] == n) return true;
    return false;
}

/* POST /api/debug/gpio — body "num=<n>&level=<0|1>". Drives a raw GPIO pin
 * high/low so an unlabeled onboard LED can be traced to its pin number by
 * eye. PIN_IR_LED (GPIO48 on the reference unit) is a WS2812, not a plain
 * LED — a raw level can clock garbage into its shift register and a
 * follow-up low just latches that garbage rather than clearing it (observed
 * live: it stayed lit after level=0) — so that pin is routed through the
 * shared illum.c driver instead, which sends a real bit-timed frame. Other
 * pins revert to input on the next reboot; the illuminator keeps whatever
 * state it was last set to (matches its normal auto-mode behaviour). */
/* POST /api/sdtest — operator-triggered SD throughput + integrity check (§3.1).
 * Manual only, by decision: the field failure was binary (the card vanished),
 * and a binary fault wants an alarm, not a benchmark. It exists because nothing
 * else here can answer "is the card healthy?" — `sdReadMs` times path resolution
 * as well as the read, so it tracks the size of the day folder rather than the
 * card, which is exactly how a healthy card was once condemned (v3.40).
 *
 * Refused while a capture or a classification is in flight: the test holds the
 * single-writer lock for ~1 s, and taking it mid-burst would stall frames the
 * detector is trying to save. */
static esp_err_t h_sdtest(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    if (!storage_sd_present()) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"no SD card\"}");
        return ESP_OK;
    }
    if (motion_active() || classify_busy()) {
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"busy saving or identifying an event - try again in a moment\"}");
        return ESP_OK;
    }

    sd_test_t r;
    storage_sd_selftest(&r);

    char errq[96];
    json_escape(errq, sizeof(errq), r.err);
    char buf[320];
    int n = snprintf(buf, sizeof(buf),
        "{\"ok\":%s,\"bytes\":%u,\"writeKbs\":%u,\"readKbs\":%u,"
        "\"writeMs\":%u,\"readMs\":%u,\"verify\":%s,\"badAt\":%u,\"err\":\"%s\"}",
        r.ok ? "true" : "false", (unsigned) r.bytes,
        (unsigned) r.write_kbs, (unsigned) r.read_kbs,
        (unsigned) r.write_ms, (unsigned) r.read_ms,
        r.verify_ok ? "true" : "false", (unsigned) r.bad_offset, errq);
    httpd_resp_send(req, buf, json_fit(__func__, n, sizeof(buf)));
    return ESP_OK;
}

/* ── SD backup downloads (FSD §7) ──────────────────────────────────────────
 * GET /api/backup/logs and GET /api/backup/captures?day=YYYY-MM-DD stream a
 * plain USTAR archive of the card's log folder or one day's captures. Captures
 * are JPEGs already, so there is no compression step, and nothing is buffered
 * beyond one chunk: each file goes out as header, bytes, padding.
 *
 * The transfer runs on its own task through an async request copy, so the HTTP
 * server task is free for status and Debug requests during a long download.
 * One backup runs at a time; a second request gets 409.
 *
 * The SD writer lock is NOT held here. Holding it for a network transfer would
 * stall every capture and classification behind a slow client, so the archive
 * can be a moment out of step with a file being written: a file that shrinks
 * mid-read is zero-filled to its header size, one that grows is cut at it, so
 * the archive stays well formed either way. Only reads happen, so a backup can
 * never change the card. */
#define BK_CHUNK (16u * 1024u)

typedef struct {
    httpd_req_t *req;
    uint8_t     *buf;
} bk_ctx_t;

static bool bk_send(bk_ctx_t *c, const void *p, size_t n)
{
    return httpd_resp_send_chunk(c->req, (const char *) p, n) == ESP_OK;
}

/* Returns false only when the client went away (the send failed). */
static bool bk_file(bk_ctx_t *c, const char *fs_path, const char *arc_name)
{
    struct stat st;
    if (stat(fs_path, &st) != 0 || !S_ISREG(st.st_mode)) return true;

    uint8_t hdr[TAR_BLOCK];
    if (tar_header(hdr, arc_name, (uint64_t) st.st_size, (uint64_t) st.st_mtime) != 0)
        return true;                       /* name the archive cannot carry: skip */
    if (!bk_send(c, hdr, TAR_BLOCK)) return false;

    FILE *f = fopen(fs_path, "rb");
    uint64_t left = (uint64_t) st.st_size;
    while (left > 0) {
        size_t want = left < BK_CHUNK ? (size_t) left : BK_CHUNK;
        size_t got  = f ? fread(c->buf, 1, want, f) : 0;
        if (got < want) memset(c->buf + got, 0, want - got);
        if (!bk_send(c, c->buf, want)) {
            if (f) fclose(f);
            return false;
        }
        left -= want;
    }
    if (f) fclose(f);

    size_t pad = tar_pad((uint64_t) st.st_size);
    if (pad) {
        memset(c->buf, 0, pad);
        if (!bk_send(c, c->buf, pad)) return false;
    }
    return true;
}

/* Streams every regular file under dir_fs as arc_prefix/<name>. Descends
 * `depth` levels into subfolders: the captures layout is captures/<day>/<hour>/
 * <file>, so a day needs one level. Skips the transient *.tmp files. */
static bool bk_dir(bk_ctx_t *c, const char *dir_fs, const char *arc_prefix, int depth)
{
    DIR *d = opendir(dir_fs);
    if (!d) return true;
    bool ok = true;
    struct dirent *e;
    while (ok && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (strstr(e->d_name, ".tmp")) continue;

        char fs[320], arc[320];
        snprintf(fs,  sizeof(fs),  "%s/%s", dir_fs, e->d_name);
        snprintf(arc, sizeof(arc), "%s/%s", arc_prefix, e->d_name);

        struct stat st;
        if (stat(fs, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) ok = bk_dir(c, fs, arc, depth - 1);
        } else {
            ok = bk_file(c, fs, arc);
        }
    }
    closedir(d);
    return ok;
}

/* One backup at a time. The semaphore is created by the first handler, and
 * every handler runs on the server task, so that first use cannot race. */
static SemaphoreHandle_t s_bk_sem;

typedef struct {
    httpd_req_t *ar;                 /* async copy: owns the socket until complete */
    char  dir[64];
    char  arc[64];
    char  fname[48];
    int   depth;
} bk_job_t;

/* The archive task. It runs outside the HTTP server task, so the server keeps
 * answering status and Debug requests for the whole transfer. */
static void bk_task(void *arg)
{
    bk_job_t *job = (bk_job_t *) arg;
    httpd_req_t *ar = job->ar;
    struct stat dst;

    if (stat(job->dir, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
        httpd_resp_set_status(ar, "404 Not Found");
        httpd_resp_sendstr(ar, "nothing recorded in that folder");
    } else {
        uint8_t *buf = heap_caps_malloc(BK_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) {
            httpd_resp_set_status(ar, "503 Service Unavailable");
            httpd_resp_sendstr(ar, "out of memory");
        } else {
            char disp[96];
            snprintf(disp, sizeof(disp), "attachment; filename=%s", job->fname);
            httpd_resp_set_type(ar, "application/x-tar");
            httpd_resp_set_hdr(ar, "Content-Disposition", disp);

            bk_ctx_t c = { .req = ar, .buf = buf };
            bool ok = bk_dir(&c, job->dir, job->arc, job->depth);
            if (ok) {
                uint8_t end[2 * TAR_BLOCK];      /* end of archive: two zero blocks */
                memset(end, 0, sizeof(end));
                ok = bk_send(&c, end, sizeof(end));
            }
            free(buf);
            if (ok) {
                httpd_resp_send_chunk(ar, NULL, 0);
            } else {
                /* Client gone or a send failed: drop the connection, so the client
                 * sees a truncated archive rather than a complete-looking one. */
                httpd_sess_trigger_close(ar->handle, httpd_req_to_sockfd(ar));
            }
        }
    }
    httpd_req_async_handler_complete(ar);
    free(job);
    xSemaphoreGive(s_bk_sem);
    vTaskDelete(NULL);
}

/* Validates synchronously (so a refusal is a normal reply), then hands the
 * transfer to bk_task through an async copy of the request. */
static esp_err_t bk_start(httpd_req_t *req, const char *dir_fs, const char *arc_prefix,
                          int depth, const char *fname)
{
    if (!storage_sd_present()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "no SD card");
        return ESP_OK;
    }
    if (!s_bk_sem) {
        s_bk_sem = xSemaphoreCreateBinary();
        if (s_bk_sem) xSemaphoreGive(s_bk_sem);
    }
    if (!s_bk_sem || xSemaphoreTake(s_bk_sem, 0) != pdTRUE) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "a backup is already running");
        return ESP_OK;
    }
    bk_job_t *job = calloc(1, sizeof(*job));
    if (!job || httpd_req_async_handler_begin(req, &job->ar) != ESP_OK) {
        free(job);
        xSemaphoreGive(s_bk_sem);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "cannot start backup");
        return ESP_OK;
    }
    snprintf(job->dir,   sizeof(job->dir),   "%s", dir_fs);
    snprintf(job->arc,   sizeof(job->arc),   "%s", arc_prefix);
    snprintf(job->fname, sizeof(job->fname), "%s", fname);
    job->depth = depth;

    if (xTaskCreate(bk_task, "bk_tar", 6144, job, 4, NULL) != pdPASS) {
        httpd_resp_set_status(job->ar, "503 Service Unavailable");
        httpd_resp_sendstr(job->ar, "cannot start backup");
        httpd_req_async_handler_complete(job->ar);
        free(job);
        xSemaphoreGive(s_bk_sem);
    }
    return ESP_OK;
}

/* GET /api/backup/logs — the whole log folder as a tar. */
static esp_err_t h_backup_logs(httpd_req_t *req)
{
    return bk_start(req, STORAGE_MOUNT_POINT "/log", "log", 0, "birdbox-logs.tar");
}

/* GET /api/backup/captures?day=YYYY-MM-DD — one day's captures as a tar. The
 * day is checked as a strict date before it becomes part of a path. */
static esp_err_t h_backup_captures(httpd_req_t *req)
{
    char query[48] = {0}, day[16] = {0};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    if (httpd_query_key_value(query, "day", day, sizeof(day)) == ESP_OK) url_decode(day);
    if (!tar_day_ok(day)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "day must be YYYY-MM-DD");
        return ESP_OK;
    }
    char dir[64], arc[64], fname[48];
    snprintf(dir,   sizeof(dir),   STORAGE_MOUNT_POINT "/captures/%s", day);
    snprintf(arc,   sizeof(arc),   "captures/%s", day);
    snprintf(fname, sizeof(fname), "birdbox-captures-%s.tar", day);
    return bk_start(req, dir, arc, 1, fname);
}

/* POST /api/erase — erase every photo and every statistic on the card (FSD §7,
 * v3.105). Guarded three ways: the body must carry confirm=ERASE exactly; it is
 * refused while an event is being saved or identified; and it is refused while
 * a backup download is running, which holds the same slot the erase takes. */
static esp_err_t h_erase(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    char body[64] = {0};
    int  len = MIN(req->content_len, (int) sizeof(body) - 1);
    if (len > 0) httpd_req_recv(req, body, len);

    char conf[16] = {0};
    form_field(body, "confirm=", conf, sizeof(conf));
    if (strcmp(conf, "ERASE") != 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"type ERASE to confirm\"}");
        return ESP_OK;
    }
    if (!storage_sd_present()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"no SD card\"}");
        return ESP_OK;
    }
    if (motion_active() || classify_busy()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"busy saving or identifying an event - try again in a moment\"}");
        return ESP_OK;
    }
    bool held = false;
    if (s_bk_sem) {
        if (xSemaphoreTake(s_bk_sem, 0) != pdTRUE) {
            httpd_resp_set_status(req, "409 Conflict");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"a backup is running - try again after it ends\"}");
            return ESP_OK;
        }
        held = true;
    }

    int photos = storage_erase_photos_and_stats();

    if (held) xSemaphoreGive(s_bk_sem);
    if (photos < 0) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"no SD card\"}");
        return ESP_OK;
    }
    char resp[72];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"photos\":%d}", photos);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* GET /api/sdhealth — the SD self-test history (/log/sdhealth.csv) as a file
 * download, so the trend can be read without pulling the card (FSD §3.1). Only
 * reads the file; running the test stays operator-triggered. */
static esp_err_t h_sdhealth(httpd_req_t *req)
{
    char  *buf = NULL;
    size_t len = 0;
    esp_err_t rc = storage_sd_health_read(&buf, &len);
    if (rc != ESP_OK) {
        if (rc == ESP_ERR_NOT_FOUND) {
            httpd_resp_set_status(req, "404 Not Found");
            httpd_resp_sendstr(req, "no SD self-test has been run yet");
        } else {
            httpd_resp_set_status(req, "503 Service Unavailable");
            httpd_resp_sendstr(req, "no SD card");
        }
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=sdhealth.csv");
    httpd_resp_send(req, buf, len);
    free(buf);
    return ESP_OK;
}

static esp_err_t h_debug_gpio(httpd_req_t *req)
{
    char body[64] = {0};
    int  len = MIN(req->content_len, (int) sizeof(body) - 1);
    if (len > 0) httpd_req_recv(req, body, len);

    long num   = field_num(body, "num=",   0, 48, -1);
    long level = field_num(body, "level=", 0, 1,  -1);
    if (num < 0 || level < 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "num and level are required");
        return ESP_OK;
    }

#if PIN_IR_LED >= 0
    if (num == PIN_IR_LED) {
        if (!illum_available()) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_sendstr(req, "illuminator driver init failed");
            return ESP_OK;
        }
        illum_set((bool) level);
        httpd_resp_sendstr(req, "OK");
        return ESP_OK;
    }
#endif

    if (gpio_debug_reserved((int) num)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "pin is reserved by camera/SD/flash — refused");
        return ESP_OK;
    }

    gpio_reset_pin((gpio_num_t) num);
    gpio_set_direction((gpio_num_t) num, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t) num, (int) level);

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/* POST /api/reboot */
static esp_err_t h_reboot(httpd_req_t *req)
{
    httpd_resp_sendstr(req, "OK");
    ESP_LOGW(TAG, "Reboot requested via API");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* POST /api/factory-reset — erase the whole NVS namespace and reboot (FSD §5).
 * This drops WiFi with everything else by design, so the reply goes out and is
 * given time to reach the browser BEFORE the erase: once the credentials are
 * gone the box can only be reached on its own AP, and a client left hanging on
 * a socket that will never answer looks like a crash rather than a reset.
 * The SD card is untouched — photos, visit log and labels all survive. */
static esp_err_t h_factory_reset(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    ESP_LOGW(TAG, "FACTORY RESET requested via API — erasing NVS");
    vTaskDelay(pdMS_TO_TICKS(700));      /* let the response drain */
    esp_err_t err = settings_factory_reset();
    ESP_LOGW(TAG, "factory reset %s — rebooting into the config portal",
             err == ESP_OK ? "done" : "FAILED");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

/* ── Start Web Server ───────────────────────────────────────────────────── */
esp_err_t web_server_start(void)
{
    if (s_httpd) return ESP_OK;   /* already running (portal path starts us early) */

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 72;     /* headroom above route count (62 as of 1.4.5) — an
                                      exact-fit cap silently drops later registrations,
                                      404ing whichever routes land last (RemoteStart v1.27;
                                      hit again at v1.51 when the count crossed 32) */
    cfg.stack_size       = 8192;
    cfg.max_open_sockets  = HTTPD_MAX_SOCKETS;   /* 12, up from default 7 — pool headroom
                                      so a fresh request doesn't stall purging a stale
                                      socket (FSD v2.13; needs CONFIG_LWIP_MAX_SOCKETS>=15) */
    cfg.recv_wait_timeout = 3;     /* down from default 5s: a stale/idle socket is
                                      reclaimed in ~3s not 5s, shrinking the worst-case
                                      first-request-after-idle stall. Still ample for a
                                      continuous OTA/model upload (chunks arrive in ms) */
    cfg.send_wait_timeout = 3;
    cfg.lru_purge_enable = true;   /* abandoned sessions must not exhaust the socket
                                      pool and wedge the server (RemoteStart v1.35) */
    cfg.uri_match_fn     = httpd_uri_match_wildcard;   /* for the /captures wildcard route */

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return ESP_FAIL;
    }
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, h_not_found);

    static const httpd_uri_t routes[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = h_root       },
        { .uri = "/stream",      .method = HTTP_GET,  .handler = h_stream     },
        { .uri = "/wifi-setup",  .method = HTTP_GET,  .handler = h_wifi_setup },
        { .uri = "/wifi-save",   .method = HTTP_POST, .handler = h_wifi_save  },
        { .uri = "/api/portal-status", .method = HTTP_GET, .handler = h_portal_status },
        { .uri = "/api/portal-confirm", .method = HTTP_POST, .handler = h_portal_confirm },
        { .uri = "/api/scan",    .method = HTTP_GET,  .handler = h_scan       },
        { .uri = "/api/wificfg", .method = HTTP_GET,  .handler = h_wificfg    },
        { .uri = "/api/wifipower", .method = HTTP_POST, .handler = h_wifipow_save },
        { .uri = "/api/stats/best", .method = HTTP_GET, .handler = h_stats_best },
        { .uri = "/api/coredump", .method = HTTP_GET,  .handler = h_coredump },
        { .uri = "/api/coredump/erase", .method = HTTP_POST, .handler = h_coredump_erase },
        { .uri = "/api/status",  .method = HTTP_GET,  .handler = h_status     },
        { .uri = "/api/motion",  .method = HTTP_GET,  .handler = h_motion     },
        { .uri = "/api/capture", .method = HTTP_POST, .handler = h_capture    },
        { .uri = "/api/focus",   .method = HTTP_POST, .handler = h_focus      },
        { .uri = "/api/focus-crop", .method = HTTP_GET, .handler = h_focus_crop },
        { .uri = "/api/focus-lock", .method = HTTP_POST, .handler = h_focus_lock },
        { .uri = "/api/detect",  .method = HTTP_POST, .handler = h_detect     },
        { .uri = "/api/time",    .method = HTTP_POST, .handler = h_time_set   },
        { .uri = "/api/days",    .method = HTTP_GET,  .handler = h_days       },
        { .uri = "/api/events",  .method = HTTP_GET,  .handler = h_events     },
        { .uri = "/api/event",   .method = HTTP_GET,  .handler = h_event      },
        { .uri = "/api/labels",  .method = HTTP_GET,  .handler = h_labels     },
        { .uri = "/api/labels/confirmed", .method = HTTP_GET, .handler = h_labels_confirmed },
        { .uri = "/api/relabel", .method = HTTP_POST, .handler = h_relabel    },
        { .uri = "/api/relabel-batch", .method = HTTP_POST, .handler = h_relabel_batch },
        { .uri = "/api/confirm", .method = HTTP_POST, .handler = h_confirm    },
        { .uri = "/i18n.txt",          .method = HTTP_GET, .handler = h_i18n          },
        { .uri = "/api/stats/daily",   .method = HTTP_GET, .handler = h_stats_daily   },
        { .uri = "/api/stats/species", .method = HTTP_GET, .handler = h_stats_species },
        { .uri = "/api/stats/hourly",  .method = HTTP_GET, .handler = h_stats_hourly  },
        { .uri = "/api/stats/images",  .method = HTTP_GET, .handler = h_stats_images  },
        { .uri = "/api/stats/reset",   .method = HTTP_POST, .handler = h_stats_reset  },
        { .uri = "/api/recheck",       .method = HTTP_POST, .handler = h_recheck_post },
        { .uri = "/api/recheck",       .method = HTTP_GET,  .handler = h_recheck_get  },
        { .uri = "/api/ipconfig",      .method = HTTP_GET,  .handler = h_ipcfg_get  },
        { .uri = "/api/ipconfig/save", .method = HTTP_POST, .handler = h_ipcfg_save },
        { .uri = "/api/settings",      .method = HTTP_GET,  .handler = h_settings_get  },
        { .uri = "/api/settings",      .method = HTTP_POST, .handler = h_settings_post },
        { .uri = "/api/ha-status",     .method = HTTP_GET,  .handler = h_ha_status     },
        { .uri = "/api/night",         .method = HTTP_GET,  .handler = h_night         },
        { .uri = "/api/night",         .method = HTTP_POST, .handler = h_night         },
        { .uri = "/api/settings/export", .method = HTTP_GET, .handler = h_settings_export },
        { .uri = "/api/sysinfo",       .method = HTTP_GET,  .handler = h_sysinfo    },
        { .uri = "/api/inat/daily",    .method = HTTP_GET,  .handler = h_inat_daily  },
        { .uri = "/api/captures/delete", .method = HTTP_POST, .handler = h_captures_delete_batch },
        { .uri = "/captures/*",  .method = HTTP_GET,  .handler = h_captures_file },
        { .uri = "/captures/*",  .method = HTTP_DELETE, .handler = h_captures_delete },
        { .uri = "/api/reboot",  .method = HTTP_POST, .handler = h_reboot     },
        { .uri = "/api/factory-reset", .method = HTTP_POST, .handler = h_factory_reset },
        { .uri = "/api/debug/gpio", .method = HTTP_POST, .handler = h_debug_gpio },
        { .uri = "/api/sdtest",     .method = HTTP_POST, .handler = h_sdtest     },
        { .uri = "/api/sdhealth",   .method = HTTP_GET,  .handler = h_sdhealth   },
        { .uri = "/api/backup/logs",     .method = HTTP_GET, .handler = h_backup_logs     },
        { .uri = "/api/backup/captures", .method = HTTP_GET, .handler = h_backup_captures },
        { .uri = "/api/erase",           .method = HTTP_POST, .handler = h_erase          },
        { .uri = "/ota/upload",  .method = HTTP_POST, .handler = h_ota_upload },
        { .uri = "/ota/from-url", .method = HTTP_POST, .handler = h_ota_from_url },
        { .uri = "/ota/from-url", .method = HTTP_GET,  .handler = h_ota_from_url_status },
        { .uri = "/api/classify",  .method = HTTP_POST, .handler = h_classify_run },
        { .uri = "/api/classify-file", .method = HTTP_GET, .handler = h_classify_file },
        { .uri = "/api/id-primary", .method = HTTP_GET, .handler = h_id_primary },
        { .uri = "/api/id-frame-debug", .method = HTTP_GET, .handler = h_id_frame_debug },
        { .uri = "/api/cloud-file", .method = HTTP_GET, .handler = h_cloud_file },
        { .uri = "/api/cloud-test", .method = HTTP_GET, .handler = h_cloud_test },
        { .uri = "/api/inat-test", .method = HTTP_GET, .handler = h_inat_test },
        { .uri = "/api/inat-refresh", .method = HTTP_POST, .handler = h_inat_refresh },
        { .uri = "/api/inat-login",   .method = HTTP_POST, .handler = h_inat_login   },
        { .uri = "/api/frameroi",     .method = HTTP_GET,  .handler = h_frameroi     },
        { .uri = "/api/heapdbg",      .method = HTTP_GET,  .handler = h_heapdbg      },
#if CONFIG_HEAP_TRACING
        { .uri = "/api/heaptrace",    .method = HTTP_GET,  .handler = h_heaptrace    },
#endif
    };
    for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(s_httpd, &routes[i]);
        if (err != ESP_OK)
            ESP_LOGE(TAG, "Failed to register %s: %s", routes[i].uri, esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "Web server started (%u routes)",
             (unsigned) (sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}
