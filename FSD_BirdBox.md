# Functional Specification Document
## BirdBox — WiFi Nest Box / Feeder Camera with AI Species Identification
**Version:** 3.105
This is **the clean, current specification**: what the device is required to do,
stated in the present tense.

It deliberately carries **no history**. The development record — what changed at
each version and why — is in
[`FSD_BirdBox_CHANGELOG.md`](FSD_BirdBox_CHANGELOG.md). Read this file to build
the thing; read that one before reopening a question that was already settled,
because many of those entries record a measurement and a rejected alternative.

---

## 1. System Overview

BirdBox is an open-source, WiFi-connected nest box / bird feeder camera built on an **ESP32-S3 camera module** running **ESP-IDF** (native Espressif SDK — no Arduino framework). It watches a nest box or feeder, detects bird activity, captures photos/short clips, identifies the species with an on-device AI model, and serves everything through its own built-in web UI: live view, capture gallery, and visit statistics.

The device is fully self-contained: no cloud service, no companion app, and no external server is required. Everything — capture storage, species identification, the web dashboard — runs on the device itself, with captures stored on a microSD card. It is designed for public/open-source users: any hobbyist should be able to buy the supported hardware, flash a release binary, join it to their WiFi via the first-boot portal, and mount it on a nest box.

```
 Bird activity ──► Camera + PIR ──► Motion detect ──► Capture (photo/clip) ──► microSD
                                                          │
                                                    Species ID (on-device AI)
                                                          │
 Browser ◄──── Web UI: Live stream | Gallery | Statistics | WiFi | OTA
```

**Development framework:** ESP-IDF v6.x (native Espressif SDK). Project structure, build system (`idf.py`/CMake), WiFi provisioning, web server, OTA and CI conventions follow the proven patterns from the RemoteStart project (`D:\SteinsRootMappe\Claude\RemoteStart`).

---

## 2. Hardware

### 2.1 Target board

| Board | MCU | Camera | PSRAM | Role |
|---|---|---|---|---|
| **Generic "ESP32-S3-CAM"** (N16R8: 16 MB flash, 8 MB octal PSRAM; ESP32-S3-EYE/Freenove-compatible camera pin map) | ESP32-S3 (dual-core LX7, vector instructions) | OV2640 | 8 MB (required) | **Primary target & the project's reference unit** (identified 2026-07-06 by SCCB probe: sensor PID 0x26, camera pin map verified live). Other S3 camera boards (XIAO ESP32S3 Sense, Freenove, S3-EYE) supported via `board_config.h`. |
| AI-Thinker ESP32-CAM (and clones on the same footprint) | ESP32 classic | OV2640 | 4 MB | Secondary/constrained target. The full firmware builds and runs: capture, streaming, gallery, SD and OTA all work, and species ID is not excluded by design — classification is an HTTPS call (§3.2), not an on-device model. What is unproven here is TLS headroom: internal DRAM is smaller than the S3's and the §5 heap guard's floor is correspondingly closer. Camera support is qualified — see the OV5640 note below. |

On the ESP32 classic the camera runs over I2S and cannot DMA into PSRAM, so the CPU copies every frame; that path is specified for the **OV2640**. An OV5640 on this MCU is not supported: it enumerates and streams, but only about one frame in ten assembles into a valid JPEG, and the loss is indifferent to pixel clock and CPU speed. The S3 has no such restriction and drives either sensor.

Exact pin maps are board-specific and defined per-board in a `board_config.h`; the FSD does not fix GPIO numbers. Required peripherals:

| Peripheral | Interface | Purpose |
|---|---|---|
| Camera sensor (OV2640, OV3660 or OV5640) | DVP via `esp32-camera` component | Photo/clip capture, live stream, motion detection |
| microSD card | SDMMC (1-bit or 4-bit) or SPI, FAT32 | Capture storage, visit log database |
| PIR motion sensor (optional) | GPIO input | Low-power wake / first-stage motion trigger |
| IR LED illuminator (optional) | GPIO output | Inside-nest-box viewing in darkness (requires IR-filter-less sensor variant) |
| Status LED | GPIO output | Boot/WiFi/portal state indication (blink patterns, RemoteStart-style) |

### 2.2 Placement variants

The same firmware supports two mounting scenarios, selected in settings (§5):

- **Nest box mode** — camera inside a closed box, close focus, IR illumination, activity is relatively rare and long-duration (nesting).
- **Feeder mode** — camera pointed at a feeder/perch in daylight, activity is frequent and short (visits of seconds), species variety is high.

The mode primarily tunes motion-detection sensitivity, capture cadence and statistics presentation; the feature set is identical.

---

## 3. Functional Requirements

### 3.1 Motion-triggered capture

- Continuous camera-based motion detection: low-resolution grayscale frame differencing against a rolling background, with configurable sensitivity threshold and a minimum-changed-area filter to reject leaves/light changes.
- **Dominant-cluster trigger with a mount-dependent size cap.** Motion fires on the largest 4-connected cluster of changed grid cells, not the zone-wide total: wind-blown foliage changes many scattered cells a little each, while a bird changes one compact blob a lot. A cluster spanning more than a cap of the 64 cells is discarded outright as wind or foliage rather than merely capped, so a smaller genuine cluster elsewhere in the same frame can still win. How much of the grid a bird covers is a property of the **mount**, not of the bird — at arm's length one fills a third of the frame, at feeder distance a handful of cells — so the cap follows a **camera mount distance** setting (§5): **close 40 cells, medium 28 (default), distant 20**. A cap set for a distant mount silently discards every bird at a close one, and **raising sensitivity makes that worse, not better**: a lower per-cell threshold marks more cells as moved, which grows the cluster toward the cap. When the only cluster in a frame is rejected for size, the device logs it (throttled to once per 5 s), and `GET /api/motion` reports `cap` (the mount's cell cap), `cells` (the last winning cluster's size), `rej` (the largest rejected cluster) and `rejN` (how many frames were rejected this way) — so the discard is visible over the network instead of silent. A climbing `rejN` with a flat `n` is the signature of a cap set too low for the mount.
- **Run HD, not SXGA — detection resolution matters (verified on-device 2026-07-13).** Detection reuses the *same* camera stream as capture (the OV2640 exposes one resolution; there is no separate low-res detect feed), differencing each JPEG decoded at 1/8. **SXGA (1280×1024) degrades detection vs HD (1280×720)** two ways: *sensitivity* — larger frames are slower to grab+decode, so the fixed-period detect loop samples less often and misses quick hops (SXGA also sits at the exact 1/8 decode-buffer ceiling, 160×128, with zero headroom and ~300 KB more PSRAM pressure — measured ~547 KB free vs ~854 KB at HD — which correlated with an OOM reboot); *framing* — SXGA's 5:4 field of view is taller/narrower and mis-aligned to a horizontal feeder, where HD's 16:9 keeps birds in-view. There is no clean fix on this sensor (a dual detect/capture stream isn't available; per-frame res-switching is too slow and its FOV change would break the ROI-crop box). **HD is therefore the locked default (§5, firmware 0.61.0).** SXGA's only advantage — more pixels for the classifier — is dissolved by ROI-crop (§3.2.3), which maximizes pixels-on-bird from HD anyway; recover perceived still sharpness with JPEG quality (lower `stream_quality`) instead. Above SXGA is unusable outright: UXGA's 1/8 (200×150) overruns the detect buffer and silently disables motion.
- Optional PIR pre-trigger: when a PIR sensor is fitted, it acts as the first stage (and, in a future battery variant, a deep-sleep wake source); camera-diff confirms before capture.
- On trigger, the device captures a **visit event**:
  - 1 full-resolution JPEG immediately, plus up to N (default 5, configurable) follow-up frames at a configurable interval while motion persists,
  - optionally a short MJPEG clip (default off — SD write bandwidth permitting).
- Debounce/cool-down (default 30 s, configurable) so one continuous visit produces one event, not dozens.
- Each event is written to microSD as `/captures/YYYY-MM-DD/HHMMSS_<seq>.jpg` plus one row in the visit log (§3.4).
- Retention: configurable cap on SD usage (default 80 %); oldest day-folders are pruned first. Events whose species ID is flagged "favorite" by the user are exempt from pruning.
- **Capture files are opened at most once per operation.** FATFS resolves a filename by scanning its directory linearly, so every avoidable path lookup costs time proportional to the number of files already in that day's folder — measured at **0.155 ms per entry** on the reference unit, against folders that reach ~2600 files on a busy day. Saving a frame therefore does not probe for a name collision (uniqueness comes from the millisecond-resolution filename, checked in RAM against the last name issued), and reading one uses `fstat()` on the open handle rather than a second `stat()` on the path.
- **The Maintenance tab carries an operator-triggered SD self-test.** It writes a fixed 1 MB pattern, reads it back, verifies it byte for byte and deletes it, reporting MB/s in each direction. The point is that the figure is **independent of directory size**, which no other number here is: `sdReadMs` times path resolution as well as the read, so it tracks how full the day's folder is rather than how healthy the card is. The test is **manual, never periodic** — the failure mode actually seen in the field was binary (the card stopped being detected at all), and a binary fault wants an alarm rather than a benchmark. It is refused while an event is being captured or classified, since it holds the single-writer lock for its duration. Each run appends a row to `/log/sdhealth.csv`, so repeated manual runs build the comparison that makes a single reading interpretable. That history is downloadable from the Maintenance tab, or as `GET /api/sdhealth` (the file as CSV), so the trend can be read without pulling the card. `sdRemounts` in `/api/sysinfo` remains the other honest health signal: any value above `0` means the card errored and was silently recovered.
- **Captures are stored in hour buckets, and the stored path never says so.** On the card a frame lives at `/captures/YYYY-MM-DD/HH/<name>.jpg`, which bounds any one directory at a single hour's captures and makes the lookup cost flat through the day instead of rising with it. Every path that leaves the device — the visit log's `first_frame` column, image URLs, API parameters, the retrain export — remains the **logical** `/captures/YYYY-MM-DD/<name>.jpg`. The bucket is derived from the filename, so the mapping needs no stored state; captures written before this layout stay where they are and are still found, because every lookup falls back to the flat location. Pre-SNTP `no-date` captures carry no hour and are never bucketed.

### 3.2 AI species identification

- Every visit event's best frame is classified on-device by a quantized bird-species model (esp-dl / TFLite-Micro int8, running on the S3's vector unit).
- Model: a compact classifier (MobileNet-class, ~1–4 MB, loaded from SD) trained on garden/feeder species. The model file lives on the SD card so users can swap models/regions without reflashing (Settings → Region, or `POST /model/upload`). **v1 default: Google's iNaturalist-birds model** (MobileNetV2, 965 species worldwide incl. a "background" guard class, Apache-2.0; distributed uint8, converted once to int8 with `tools/convert_model_int8.py` — see `docs/MODEL.md`) — global rather than the originally-planned Northern-Europe-only list, since it's a proven, freely downloadable model that covers the Northern-Europe species; purpose-trained regional models remain the intended upgrade path.
- Output per event: top-3 species with confidence scores; results below a configurable confidence threshold (default 60 %) are labeled **"Unidentified bird"** rather than guessed.
- Species names display in a user-selected language (Settings → Species name language: English or Norwegian; see `species_i18n.c`); the scientific (Latin) binomial is always shown alongside it regardless of language, so identification is never ambiguous.
- A "no bird" class guards against false triggers (squirrels, wind); such events are kept but flagged, and can be auto-pruned.
- The user can correct a wrong label from the gallery; corrections are stored with the event (and can optionally be exported to help improve the shared model — see §9).
- **ESP32-classic fallback:** on non-S3 hardware inference is disabled or limited to bird/no-bird; the UI shows captures as "Unclassified". All other features work identically.
- Classification is asynchronous: capture and storage are never delayed waiting for inference; the label attaches to the event when ready (typically < 5 s later).

#### 3.2.1 Species-model data sources — evaluation, current selection, and regional-retrain path

This section records why the v1 model was chosen and what the realistic upgrade paths are, so the choice is auditable and a future maintainer doesn't re-tread the same search. Researched 2026-07-07.

**The hard constraint** is the device, not the availability of bird data. A drop-in model for BirdBox must be: fully **int8**-quantized (input *and* output), input **1×224×224×3** RGB, built only from the ops the firmware registers (`CONV_2D`, `DEPTHWISE_CONV_2D`, `ADD`, `AVERAGE_POOL_2D`, `FULLY_CONNECTED`, `SOFTMAX`, `PAD` — i.e. MobileNet-family; `PAD` was added in firmware 0.49.0 for Keras MobileNetV2's `ZeroPadding2D`, FSD v1.68), **≤ ~4.5 MB** to fit flash/PSRAM budget with a ~3 MB tensor arena, and shipped with an index-aligned label file. Most public "bird recognition" resources fail one of these before accuracy even enters the picture.

**Sources evaluated and *not* usable as-is (and why):**

| Source | What it is | Why it can't be dropped in |
|---|---|---|
| **BirdNET** (Cornell/TU Chemnitz) | The mature open bird-ID model, ~984 NA+EU species | **Audio**, not vision — needs an I2S mic (out of v1 scope, §11); models are **CC-BY-NC-SA** (non-commercial). Different modality entirely, not a variant of this model. |
| **Merlin Bird ID Photo** (Cornell) | Best-in-class consumer photo ID | **Closed source** — no redistributable model or weights. |
| **NABirds** (Cornell/Visipedia), **CUB-200-2011** (Caltech-UCSD) | Annotated image *datasets* (~400 / 200 species, N. America) | Datasets, not models — research-oriented licensing, no license-clean pre-quantized TFLite export. Would require full retraining, and species coverage is North-American. |
| **OSEA** | Offline tool, claims 10,000+ species, pretrained model | Sized for phone/CLI; adapting to an ESP32's ≤4.5 MB / 3 MB-arena budget is a project, not a swap. |
| **birder** (PyPI) | Apache-2.0 wildlife-CV framework, incl. MobileNet + quantized variants | **PyTorch** — needs a PyTorch→ONNX→TF→TFLite conversion, and *some* bundled weights derive from **CC-BY-NC**. Promising but not turnkey. |
| **Kaggle "450/525 bird species"** trainings (e.g. MobileNetV2, ~96 %) | Community training repos | Training repos over Kaggle datasets, not int8 TFLite; species sets skew to showy/global birds, thin on European garden species; per-uploader licensing is inconsistent. |
| **astrocoding/model-ai-bird-classification-tflite** | A MobileNetV2 **TFLite** bird model — closest in format | Small/undocumented species set, likely float32 (would still need `convert_model_int8.py`), license unspecified. Worth a look only if its label set happens to suit. |

**Current selection (v1 default) — Google/Coral iNaturalist-birds, and why it wins:** it is the only freely available model that already satisfies *every* device constraint at once — MobileNetV2 (ops match), 224×224 RGB, ~3.9 MB after int8 conversion, ships with an index-aligned label file, 965 species covering the Northern-European garden/feeder set plus a `background` guard class, and — decisively — **Apache-2.0**, the only commercially-clean license among the credible candidates. Its one documented weakness is that it's *global*, so it can produce geographically absurd top-1 guesses for anything off-threshold (e.g. "Wild Turkey"/"Greater Roadrunner" surfaced during unrelated testing); the confidence threshold + `background` guard contain this, and it never emits a confident wrong label above threshold (acceptance criterion §12.3). Conversion caveat: the Coral download is uint8 and modern TFLM is int8-only, hence the one-time `tools/convert_model_int8.py` requantization (per-channel symmetric weights, ½-LSB worst case) documented in `docs/MODEL.md` and [[tflm-int8-conversion]].

**Intended upgrade path — a regional retrain, not a different database.** The highest accuracy-per-effort improvement is a **Northern-Europe-subset retrain of this same iNat lineage**, not sourcing a new dataset: same Apache-2.0 provenance, same proven on-device format, but a smaller label set → smaller/faster model and far fewer out-of-region false positives. Sketch of the pipeline (offline, on a PC/GPU — none of this runs on the device):
1. **Species list:** define the target Northern-European garden/feeder/nestbox species (align with the `species_i18n.c` Norwegian table already curated for ~80 species).
2. **Data pull:** fetch labeled images per species from **iNaturalist** (research-grade observations, CC-licensed) and/or **GBIF** occurrence media — filter to the target list and to a sane per-species count.
3. **Transfer-learn:** start from a MobileNetV2 224×224 backbone (ImageNet or the iNat-birds weights), retrain the classifier head (and optionally fine-tune upper blocks) on the regional set, keeping the op set within the seven the firmware registers.
4. **Quantize:** post-training **full-int8** quantization (input+output int8) with a small representative image set — or, if a uint8 export is produced, reuse the existing `tools/convert_model_int8.py`.
5. **Package & install:** emit `<region>.tflite` + index-aligned `<region>.txt`, drop onto SD or `POST /model/upload`, select under **Settings → Region / species model**. No firmware change — the model is data on the SD card by design.

This stays consistent with §9's "shared model improvement" idea (user label-corrections could feed such a retrain) and keeps the device's plug-a-model-on-the-card contract intact.

**Concrete next step — a Nordic/boreal retrain (scoped 2026-07-09).** Prompted by a live miss: the reference unit repeatedly captured a Siberian Jay (*Perisoreus infaustus* — "Lavskrike"), correctly logged every time as "Unidentified bird." Investigation found this isn't a framing/blur/exposure bug (some of the captures were sharp) — the v1 model's 965-species label set simply doesn't contain the species at all (confirmed against the actual Coral label list), and it's also absent from the `species_i18n.c` Northern-European table, so the region filter excludes it too. A GitHub-wide search for a ready-made replacement (any TFLite bird model, any license) turned up nothing better: every alternative found is in the same "~1000 common feeder/garden species" tier, so swapping models wouldn't fix this — coverage of boreal specialists is a gap across the ecosystem, not just this one model. This sharpens step 1-2 of the retrain sketch above into a concrete plan:
1. **Species list:** audit the existing `species_i18n.c` ~80-species table against a broader taxonomy reference for gaps like Lavskrike, and extend it to ~100-150 species covering boreal specialists (Siberian Jay, Siberian Tit, Three-toed Woodpecker, etc.) alongside the existing common feeder/garden set. Google's **SpeciesNet** (`google/cameratrapai`, Apache-2.0, a camera-trap-specific classifier covering 2000+ species incl. Siberian Jay) is a useful cross-check for which species have real camera-trap-viable training signal behind them, but is **not** a usable data or model source directly — it's an EfficientNetV2-M two-model ensemble (object detector + classifier) built for desktop/cloud inference, far outside this device's ≤4.5 MB int8 MobileNet budget, and its 65M-image training corpus isn't published/redistributable (only trained weights are). Checked LILA BC (the camera-trap dataset library behind MegaDetector/SpeciesNet) for a usable Nordic image source directly — found none; its public datasets skew North America/Africa/South America.
2. **Data pull (unchanged in source, sharpened in method):** iNaturalist research-grade observations + GBIF occurrence media remain the realistic image source, filtered to the target species list and a Nordic/Fennoscandian region.
3. **Close the domain gap (new):** every real capture examined today was edge-clipped, motion-blurred, extreme-close-range, or some combination — nothing like the clean centered medium-distance photos iNaturalist/GBIF mostly contain. Training on those as-is risks a model that's accurate in benchmarks but not on this device's actual images. Mitigate by augmenting the pulled images with synthetic motion blur, aggressive edge-clipping crops, and close-range perspective distortion before training, deliberately matching this camera's real capture conditions rather than generic bird photography.
4. **Transfer-learn from the current `inat-birds-v1` checkpoint** (not ImageNet from scratch), retrain the head and optionally fine-tune upper blocks on the expanded regional set — same MobileNetV2 224×224 architecture, same op constraint (seven builtins since 0.49.0).
5. **Quantize/package/install unchanged** (steps 4-5 of the sketch above): `tools/convert_model_int8.py`, `<region>.tflite` + `<region>.txt`, SD card or `/model/upload`, no firmware change. The new model's label set would already be Nordic-scoped, so the region filter becomes a no-op for it rather than needing new logic.
6. **Validate** against already-known-hard real captures (today's Lavskrike and sheep events) before any field redeployment — a concrete regression check rather than only benchmark accuracy.

Not yet scoped: exact per-species image-count targets, training-infra setup (a Colab GPU session is sufficient — training itself is cheap; data collection and the augmentation pipeline are the real effort), and how many of the ~100-150 target species end up obtainable at usable quality from iNaturalist/GBIF — those are only knowable once the data-pull step actually runs.

**Shipped as a lighter-weight alternative to a retrain — the region *filter*.** Rather than a new model, **Settings → Species set → Northern Europe only** restricts the *existing* global model's output to the ~80-species Northern-European set (the same `species_i18n.c` list, matched by Latin binomial): at inference the ranking skips any class whose binomial isn't in the set (the `background` guard and any no-binomial label are always kept), so the model physically can't return an out-of-region species. Confidence is deliberately **not** renormalized — an out-of-region animal simply loses its winning class and the best in-region score falls below the threshold, landing as "Unidentified bird" instead of a confident wrong guess. It's a decision-layer restriction, so inference speed and in-region accuracy are unchanged; it only removes out-of-region false positives (the "Wild Turkey at a Norwegian feeder" failure mode). Robustness: the filter auto-disables for a model whose labels don't match the set (0 in-region labels → no filtering), so pairing it with an unrelated model can't blank every result; the Debug tab reports the in-region label count. Default off (global), so the device ships region-neutral. This is the pragmatic first rung of the retrain ladder above — most of the false-positive benefit, none of the training infrastructure.

#### 3.2.2 Closed-loop retraining pipeline (human-in-the-loop) — end-to-end feature and build plan

Scoped 2026-07-11. §3.2.1 records *which* model and *why*, and sketches the offline retrain in the abstract. This section formalizes the **operational loop** that turns everyday use into model improvement: a human confirms species on the device → those confirmations become a labeled dataset on a PC → a fine-tune produces an improved model → it is quantized and pushed back to the SD card. Each pass tightens accuracy on the local species set under this device's real capture conditions — the domain gap stock photography can't close (§3.2.1 step 3). It is the concrete realization of §9's "user label-corrections feed the shared model," kept fully local (no telemetry; nothing leaves the device automatically).

**Four stages, and what already exists.** Three of the four are built; the fine-tune in the middle is the gap.

| Stage | Mechanism | Status |
|---|---|---|
| 1. Human label collection on the device | Gallery ✎relabel / ✓confirm / 🔍identify write the `corrected` column; 5 per-image states; **Near threshold** rescue filter (§3.4/v1.65); double-click = no-bird. Images already on SD as captures. | **Built** (fw 0.47.1) |
| 2. PC-side retrieval | `GET /api/labels/confirmed` → `training-data/export-labels.ps1` → `dataset/<class>/*.jpg` + `labels.csv`; idempotent. `pull-new-captures.ps1` for blind pulls. | **Built** |
| 3. Off-device fine-tune | — | **Not built** (core new work) |
| 4. Quantize + install + close loop | `tools/convert_model_int8.py` (uint8→int8); `POST /model/upload` accepts `<region>.tflite` + index-aligned `.txt` into `/sd/model`; no firmware change. | **Partial** — install path exists; validation, versioning, and label-map regen do not |

**The new work (gaps):**
1. **Training script (stage 3, the core).** Transfer-learn from the `inat-birds-v1` MobileNetV2 224×224 checkpoint (not ImageNet from scratch), retrain the head and optionally upper blocks on the merged set (device `dataset/` + iNat/GBIF stock for pose diversity, §3.2.1 steps 2-3), with the capture-condition augmentation of §3.2.1 step 3 and class-weighting for the inevitable per-species imbalance. Must stay within the seven registered ops (§3.2.1) and the ≤4.5 MB / ~3 MB-arena budget. Runs offline on a Colab GPU.
2. **Label-map / model contract (stage 4).** The device maps output index → name from the index-aligned `.txt` sidecar, and `species_i18n.c` maps those to Norwegian. A retrain — especially a reduced Nordic class set — reorders classes, so the `.txt` **and** the `species_i18n` entries must be regenerated from the *same* class list the training used. This coupling is the sharpest correctness risk: a mismatched label file mislabels every inference silently.
3. **On-device validation harness (stage 4).** Before trusting a candidate, run it over a held-out set of already-labeled real captures via `POST /api/classify` and compare top-1 accuracy against the current model (a concrete regression check per §3.2.1 step 6, not just benchmark accuracy). Gate the install on it.
4. **Model versioning / rollback (stage 4).** Keep the prior `.tflite` so a regressive retrain reverts — mirrors the OTA rollback posture (§8).
5. **Stage 1/2 polish (optional).** Guard human-labeled captures against retention pruning (§7) so training candidates aren't deleted before export; a scheduled `export-labels` refresh instead of manual runs.

**Build plan — prove the loop small first.** The recommended sequence front-loads the end-to-end proof over species breadth:
- **Phase A — data + decision.** Choose the class set; start deliberately tiny (e.g. Dompap ♂/♀, Nøtteskrike, Lavskrike, `no_bird`). Build the stock-image fetcher and the dataset assembler (merge device+stock, train/val split).
- **Phase B — training.** Get a float model that beats stock on the held-out val set.
- **Phase C — quantize + contract.** Int8 convert; regenerate `.txt` + `species_i18n` from the class list; op/size check.
- **Phase D — validate + install.** Run the on-device harness; if better, `/model/upload`; retain the old model.
- **Phase E — ergonomics (optional).** Scheduled pull; pruning protection.

A throwaway ~3-class proof through Phases A-D validates the whole pipeline (and de-risks the label-map coupling and the int8 accuracy drop) before scaling to the ~100-150 species of §3.2.1.

**Effort estimate.** Engineering is small; **data volume is the long pole.**

| Item | Focused-work effort |
|---|---|
| Class-set decision + label-contract design | 0.5 d |
| Stock-image fetcher (iNat/GBIF, dedup, baseline-JPEG) | 1 d |
| Dataset assembler (merge, split, class weights) | 1 d |
| Training script (transfer-learn, augmentation, op-constraint) | 1.5-2 d |
| Quantize + representative-set wiring (converter exists) | 0.5-1 d |
| Label `.txt` + `species_i18n` regeneration from class list | 0.5 d |
| On-device validation harness (`/api/classify` over held-out set) | 1 d |
| Model versioning / rollback + docs | 0.5 d |
| Automation + pruning-protection (optional) | 0.5-1 d |
| **Engineering total** | **≈ 6.5-8.5 days** |

The gating cost is **not** engineering: a usable retrain needs on the order of **150-300+ confirmed images per priority species across varied visits, light, and individuals** (variety over raw count). At the reference unit's current capture/label rate that is **weeks of passive collection plus human labeling time** — realistically 3-8 weeks to a first usable Nordic set, though the 3-class proof can start with far fewer. This matches §3.2.1's "data collection and the augmentation pipeline are the real effort."

**Risks:** (1) label-map/model coupling — regenerate `.txt` + `species_i18n` together or every label is silently wrong; (2) int8 quantization can erode the fine-tune's gain — the validation harness is the guard; (3) label noise (e.g. the fat-fingered `"dom"` typo-class, v1.51-53) needs a cleaning pass in the assembler; (4) a fine-tuned graph must not introduce an op outside the registered seven (`train.py`'s verify step checks this — it's how `PAD` was caught).

#### 3.2.3 Image → model-input contract (how a picture becomes classifier input)

**This is the single most skew-prone part of the pipeline. The rule is absolute: the preprocessing that turns a JPEG into the model's input tensor must be byte-for-byte the *same operation* during training (`train.py`) and on-device inference (`classify.cpp` `decode_to_input`). Any divergence silently mistrains/misclassifies — it cost a whole model generation (v0.2), see below.**

The model input is a **fixed `1×224×224×3` int8 tensor**. A camera frame of any resolution/aspect must be reduced to exactly that. The contract has three stages, identical on both sides:

1. **Decode to RGB.** Device: `esp_jpeg` decodes the JPEG at a power-of-two downscale (1/2…1/8) chosen so the crop region still exceeds 224 px (baseline JPEG only). Training: `tf.io.decode_image(..., channels=3)`. Both yield RGB.
2. **Geometry — crop a square, never stretch.** Take a **square region** of the frame and resize it to 224×224 with **nearest-neighbour** sampling (`sx = x*side/224`). The square is:
   - **Whole-frame mode (`detect_zoom` off, the default):** the largest **centered** square, `side = min(w,h)` — the classic center-crop. This is **aspect/resolution independent** (a centered square is the same shape whether the source is 16:9, 4:3, or 5:4). ***Never* squash the full rectangle into the square** — squashing distorts the bird's proportions differently per source aspect and is the v0.2 skew (see below).
   - **ROI mode (`detect_zoom` on):** a square centered on the **motion ROI** (`motion.c`'s winning cluster, logged in the visit-log `roi` column as `"x0-y0-x1-y1"` fractional), `side = max(roi_w, roi_h)` clamped to the frame, so the bird fills the input regardless of where/how big it was in frame. Exact math: `classify.cpp` `decode_to_input` (`rx0 = roi.x0*w+0.5`, square-expand on ROI center, clamp to frame). Training must crop each image to its logged ROI with the same math.
3. **Quantize to the int8 contract.** Input tensor is **int8, zero_point 0, scale 1/128**. The firmware feeds `pixel ^ 0x80` (== `pixel − 128`) straight in and does **not** apply the tensor's scale/zero-point (`classify.cpp:420-427`). So the model must be trained on `x = (pixel − 128) / 128 ∈ [−1, 1)` and quantized so the input tensor has `zero_point == 0`. Output is int8; the head stays within the **seven registered builtins** (`CONV_2D, DEPTHWISE_CONV_2D, ADD, AVERAGE_POOL_2D, FULLY_CONNECTED, SOFTMAX, PAD`) and the ~4.5 MB / ~3 MB-arena budget. `train.py`'s verify step asserts input dtype/shape/zp, the op set, and output dtype before an artifact is allowed to ship.

**Why this section exists (the v0.2 lesson).** `train.py` originally *stretched* the whole frame to 224² (`tf.image.resize`) while the device *center-cropped* it. The model learned stretched geometry, was served center-cropped geometry, and confidently misclassified a clear off-aspect Dompap as Lavskrike — while validating at a fake 99% because the leaky per-frame split hid it. Fixed in the v0.3 `train.py` by replacing stretch with the device-matching `center_square()`. Corollary rules:
- **Rotation** (§5): 0/180° are baked into the saved JPEG; 90/270° are applied as an index permute in `decode_to_input`. Training crops in raw-frame axes, so a 90/270° *display* rotation would reintroduce a train/serve mismatch — retrain at the deployed rotation, or in raw-frame space.
- **Resolution is a training-data contract, not a quality knob.** Extra pixels never reach the model (everything ends at 224²); what matters is that capture aspect matches what the model was trained on. Center-crop makes the model aspect-independent; ROI-crop additionally makes it position/scale independent. After any NVS wipe, re-verify `res` (and `sens`/`zone`/`conf`) — a reset to a different resolution/aspect silently degrades classification.
- **ROI availability:** the ROI is only useful for training if it was logged — logging was decoupled from `detect_zoom` in fw 0.60.0, so only captures from 0.60.0 onward carry a `roi`; earlier frames are whole-frame-only.

### 3.3 Live streaming / remote viewing

- MJPEG live stream over HTTP (`/stream`), viewable in any browser on the LAN — embedded in the web UI's Live tab and usable as a direct URL (e.g. as a camera source in Home Assistant/VLC).
- Configurable stream resolution/quality, independent of capture resolution; default 800×600 to keep capture quality unaffected.
- At most 2 concurrent stream clients (memory bound); further clients get HTTP 503 with a clear message.
- **Frame-rate cap.** `GET /stream?fps=N` limits the stream to N frames per second, N from 1 to 30. Any other value, or no parameter, is full rate. The Live view's *Stream rate* selector sets it: Full (about 5 fps at HD, the camera's own rate), Medium (2 fps) or Low (1 fps). The cap is per stream and is not saved. It reduces the work of sending frames, which is the main heat from streaming; the camera keeps running at its own rate. A stream runs at no more than 2 fps, whatever rate was chosen, in two cases: while the chip is warm (§5), and while a second stream is open at the same time. The second case protects motion detection, which two full-rate streams starved (0 frames, about 4.25 s per pass on `.37`); with two streams at 2 fps the detector stayed near its normal pace. A single stream runs at the viewer's rate. The Live view's status line says `stream reduced to 2 fps` beside the temperature when the warm case applies. Each cap lifts on its own, and the chosen rate returns when both are clear.
- Streaming and motion detection coexist: while a client streams, motion detection keeps running (detection uses its own low-res frames).
- Remote (outside-LAN) viewing is explicitly **out of scope for the device itself** — no cloud relay, no port-forwarding automation. The documented path is the user's own VPN (WireGuard/Tailscale) to their LAN. This is a deliberate security decision for an open-source device.

### 3.4 History & statistics

- Every visit event is appended to a visit log on SD (`/log/visits-YYYY-MM-DD.csv`, append-only, one file per day): timestamp, species, confidence, frame count, file paths, user correction.
- **Statistics are served from a cache, not re-read per request.** The aggregate of every day before today is built once and kept until a visit log is rewritten (relabel, confirm, recheck, a day or stats reset), the date changes, or the card is remounted; each request then adds only today's file. The finished result is reused until a new row is appended, so the several requests behind one Stats view cost one read, and Home Assistant's periodic refresh shares the same cache. The daily series keeps the newest days when there are more than its bucket limit.
- **Per-day capture counts are maintained, not recounted.** The day lists in the Gallery and Maintenance tabs show how many captures each day holds. Those counts are cached and kept current in place — a saved frame adds one, a deleted one subtracts one, and removing a day, a failed write or a remount drops that day's figure so the next request recounts it. The cache is filled in the background shortly after boot. The Stats tab's day picker asks for dates only and never pays for counts.
- Each row also carries a **per-frame diagnostic column** — one entry per frame the online classifier scored: `<binomial>=<pct>` for an accepted species, `<binomial>?=<pct>` when the frame was scored but the species was not accepted, or `err:<reason>` when the call itself failed (`net`, `tmo`, `up`, `norep`, `401`, `http`, `429`, `cooldn`, `jpeg`, `mem`, `init`, `notok`). The reason is recorded, not just the fact of failure, because it is what makes an unclassified event self-explaining afterwards: an event the box never got an answer for and one the classifier genuinely was unsure about look identical in the log otherwise, and the two call for opposite remedies — fix the transport, or move the threshold.
- **Sending a crop of the motion area is on by default.** A frame is always identified whole first; only when that yields nothing is a close crop of the moving area also tried, and the better result kept. It therefore cannot do worse than the whole frame alone, and it markedly helps the small, off-centre and edge-clipped birds this camera sees most. The cost is one extra request on a frame that had already failed — time, not accuracy.
- **Requests made are counted separately from frames sent.** A frame that the whole image cannot identify costs a second request for its crop, so a hard event can make twice the requests it sent frames. The request count is what accounts for an event’s time, and it is reported rather than left to be inferred from a shortfall in the arithmetic.
- **The number of frames actually sent is reported, beside the number saved.** Since scoring stops at the verdict, a clear bird is normally settled by one or two frames while several more sit unsent on the card. Showing only the saved count alongside the classification time implied every one had been uploaded, which overstates both the work done and the time each frame costs.
- **Scoring stops as soon as the verdict is decided.** An event’s frames are scored one at a time and uploading stops the moment the acceptance rule is satisfied — two frames agreeing, or a single frame clearing the much higher solo bar. A lone frame must be far more certain precisely because nothing corroborates it. Frames that could not have changed the outcome are never sent, because each upload is radio and processor time taken from watching the feeder.
- **“Last identified” is one record.** The species name, its binomial, the confidence and the frame they came from are updated together and only when a real species was identified. A “no bird” or “unidentified” verdict is logged and drives the live view’s *current* state, but never becomes the last identification — so the last-ID display can never name one thing while linking to another. A recheck takes the record over only when its visit is newer than the current one.
- **Visit viewer.** A motion event is a burst of frames, so clicking a capture opens the whole visit rather than one still: the chosen frame large, the visit’s other frames below it as clickable thumbnails that swap into the large view (arrow keys navigate, Escape closes). Reachable from the live view’s last-identified badge, a Gallery tile, and a Stats species image. The frame list is derived once on the device from the visit log — an event runs from its own logged first frame up to the next one — so every view agrees on which frames make up a visit. If the request fails the click falls back to opening the raw image, and the underlying link still works without JavaScript.
- **Gallery tab:** browse captures by day; each event's first frame is badged with its species + confidence (joined from the visit log by frame path, localized to the display language); view full-size frames, delete a single capture, multi-select + delete, delete a whole day (photos only), or **wipe a day** (photos + that day's statistics in one action). Favorites (pruning-exempt) and in-gallery label correction remain deferred.
- **Statistics tab:**
  - visits per day/week/month (bar chart),
  - species leaderboard (distinct species, visit counts, first/last seen),
  - activity-by-hour-of-day profile,
  - "new species" flag when a species appears for the first time.
- **The costs that are ours are reported to Home Assistant, not only over HTTP.** How long saving an event blocked the detector, what reading one frame back off storage costs, and how many frames an event actually sent are published alongside the remote service’s own latency — because a duty cycle is only visible as a trend, and a figure that can only be polled by hand is not watched.
- **The work the detector does inline is timed too.** Capturing an event — grabbing each frame of the burst and writing it to storage — and handing the event to the classifier both run inside the detection task, so both are time the box is not watching. Each is reported separately, with its worst case since boot and today.
- **iNaturalist’s own response time is reported separately from the event’s total.** One round trip and one whole classification are different questions: an event’s total rises both when the remote service slows and when more frames are sent, so the two are published side by side and neither is left to be inferred from the other. Both are omitted until something has actually been classified rather than reported as a sentinel value.
- **The fast-burst gap and the last classification’s duration are published to Home Assistant.** Both matter as trends rather than readings: the burst exists to catch a bird that stops for under a second, so a gap that drifts upward means short visits are being missed with nothing else to show it; and the classification duration is what decides whether the queue keeps up, so it is graphed beside the queue depth it explains. The duration is omitted until something has been classified rather than published as a sentinel value.
- **The Home Assistant device name is a setting (default `BirdBox`).** Entity IDs in Home Assistant start with the device name, so two units on one broker need different names; the name is set on the Settings page as "Device name in HA" and is refused if it contains a quote, a backslash or a control character. The name changes the entity IDs HA creates for new entities; entities that already exist keep their IDs unless renamed in HA. Each unit's MQTT topics and unique IDs stay tied to its own MAC, so two units never share data.
- **Network work is kept off the detection core.** The detector runs on one core and the classifier, together with the network stack that carries its uploads, on the other. Detection is the time-critical path — a bird that is missed cannot be recovered, whereas an upload that takes longer only arrives later — so when the two compete the detector keeps its core.
- **A slow detect frame says which half was slow.** Each frame separately reports the time spent waiting for the camera and the time spent decoding it, with the worst of each since boot and today, in `/api/motion`, the Debug tab and Home Assistant. The detect cadence is a duty cycle rather than a fixed rate — it degrades when the box is busy — so it is published as a trend, and split in two so the trend distinguishes frames failing to arrive from the processor being taken elsewhere. The post-event cool-down is a deliberate pause and is not counted in the cadence; the capture time that precedes it has its own figure.
- **Reading a saved frame back off the card is timed.** Each frame scored must be read from storage before it can be identified, and that cost is charged to the classification even though the identification service has no part in it. It is reported separately so a slow card is not mistaken for a slow service.
- **Every diagnostic on the Debug tab explains itself.** Each row carries the same (i) affordance the Settings tab uses, giving the field’s meaning, a healthy value and what a wrong one indicates — because a number with no scale is not a diagnostic. The timing of classification is shown there too, with the remote service’s own response time separate from the event total.
- **The detector reports itself.** Every compared frame publishes how many frames have been processed, the measured gap between them, how much of the zone changed, the dominant cluster’s share and cell count, the threshold it had to beat, whether a global light step suppressed it, and a count of failed decodes — in `/api/motion` and the Debug tab. The trigger-derived counters are last-trigger snapshots and read zero whether the detector is seeing nothing, rejecting everything, or not running, so they cannot answer “is detection working?”; these can, without attaching a serial console.
- **Classification backlog is visible.** The event queue (16 deep) reports its live depth, its high-water mark since boot and today and a count of events dropped after the 15 s enqueue wait, in `/api/status`, `/api/sysinfo`, the Debug tab, Home Assistant, and as a badge on the live view that appears only while work is waiting. The peak is reported because a 60 s sample cannot see a burst that fills and drains between polls, and the drop count because an event discarded for want of a queue slot is work the box silently threw away — previously reaching nothing but the serial log.
- **How often the box reports to Home Assistant is configurable** (30–600 s, default 30 s). Nothing reported there changes meaningfully inside a minute, and the worst-case readings are running maxima kept in the firmware, so a slower sample still shows them; the counts are reported as today’s totals, which the firmware keeps. A short interval buys detail on the few values that move quickly and costs a larger history; the right choice depends on whether the box is being diagnosed or simply watched.
- **Worst cases and day counts are kept in the firmware, since boot and per day.** The slowest frame grab, frame decode, detect cadence, capture time and classifier hand-off, the classification queue peak and the free-heap low-water mark are each kept as a since-boot value and a value for today. Today is the local calendar day; it rolls at midnight, and until the clock is set (SNTP) nothing is filed under a 1970 date. The day counts are the WiFi reconnects, capture events, motion triggers, camera recoveries, oversized-cluster rejections and classification drops, reported as today’s total. The visit count and the false-positive count come from the persistent visit log; the false-positive count stays all-time, and the visit count is reported both all-time and for today (see below). The values appear in `/api/sysinfo`, the Debug tab and Home Assistant, which exposes each worst case as a since-boot and a today sensor. Day state is in RAM, so it starts again at boot.
- **Bird visits are counted for today as well as in total.** The visit total is the count of visits in the visit log, kept for all time. Today's count is the same log read for the local day, so it resets at midnight and is zero until the clock is set. Both appear in Home Assistant (today as a measurement sensor, the total as the visits trend) and in `/api/sysinfo` and the Debug tab. Today's count is refreshed when a visit is logged, so it moves together with that visit's outcome.
- **Bird visits are counted for today as well as in total.** The visit total is the count of visits in the visit log, kept for all time. Today’s count is the same log read for the local day, so it resets at midnight and is zero until the clock is set. Both appear in Home Assistant (today as a measurement sensor, the total as the visits trend) and in `/api/sysinfo` and the Debug tab. Today’s count is refreshed when a visit is logged, so it moves together with that visit’s outcome.
- **Reporting to Home Assistant never runs on the messaging client’s own task.** The client notifies the firmware that it has connected; the firmware does the announcing from its own task, where the memory it needs is accounted for.
- **The interface reports when it is out of date.** The page carries the firmware build it was served from and compares it against the running device on every status poll; a mismatch raises a banner naming both versions with a Reload button. Because the whole interface is one page carrying its own script, a cached copy renders current data with old code — a new control simply does nothing while every device-side check passes — so the page says so rather than leaving it to be mistaken for a fault.
- The UI page is served `Cache-Control: no-cache, must-revalidate`, so a browser revalidates it instead of reusing a stale copy. The whole interface is one page carrying its own script, so without this a browser can keep running a previous release’s JavaScript after an update — the device reports the new version while the tab behaves like the old one.
- Charts are rendered client-side in the web UI from JSON APIs (§6); the device only serves data, keeping firmware HTML small (RemoteStart pattern: single-file embedded UI, no external CDN dependencies — the UI must work with no internet access).
- Time base: SNTP, server configurable in Settings (default `pool.ntp.org`), timezone configurable (default `Europe/Oslo`, auto-DST). Capture files are date-time named (`YYYY-MM-DD_HH-MM-SS.jpg`) under a `YYYY-MM-DD/` day-folder.
- **Offline / no-NTP fallback (§3.4.1):** on a network without a reachable NTP server (no internet uplink, or UDP-123 blocked), SNTP never syncs and the clock stays at ~1970 — so captures fall back to `/captures/no-date/`. To avoid this, the web UI posts the **browser's clock** to `POST /api/time` on page load and before every snapshot; if (and only if) SNTP hasn't synced, the device sets its clock from it (`settimeofday`, sanity-checked > 2023) and re-applies the timezone. SNTP remains authoritative — a browser clock never overrides an already-synced time. Any captures already stranded in `no-date/` from before the clock was set stay there (harmless); new captures are correctly dated. The current device time and its source (`ntp`/`manual`/`none`) show in the live-view status line and the Debug tab (`time`/`clockSrc` in `/api/status` + `/api/sysinfo`).
- The timezone (`g_settings.timezone`, POSIX form) is applied at boot right after settings load — before any capture path uses `localtime` — not only on WiFi connect, so date folders/filenames and the displayed time are in local time from the first frame.

### 3.5 Camera watchdog & recovery

**Problem (observed in the field, firmware ≤0.18.0):** after several hours of running, the OV2640 can stop delivering frames — `esp_camera_fb_get()` returns `NULL` on every call while SCCB still reads the sensor PID, so `camPresent`/`camPid` look healthy but the live stream and captures are dead. The stall survives a soft `/api/reboot` (the ESP32 restarts but the sensor stays powered and latched); only removing the sensor's VDD clears it. Confirmed live: a battery disconnect restored video where a reboot did not.

**A worse failure mode, and the design lesson (learned in live test of the first cut).** As the reference unit's camera degraded, a second mode appeared: instead of returning `NULL`, `esp_camera_fb_get()` **spins CPU-bound** on corrupt frames (`cam_hal: NO-SOI` in the log). The first watchdog cut (a) held a camera mutex *across* `fb_get()` and (b) ran at low priority, started *after* `motion_start()`. Both were fatal: the spinning grab (in the prio-4 motion task) starved the prio-1 `app_main` before it ever reached `camera_watchdog_start()`, so the watchdog never launched; and even if it had, the mutex held by the spinning grab would have blocked recovery forever. So the broken camera prevented its own recovery. The redesign below fixes both.

**Detection.** All frame grabs go through `camera_grab()`/`camera_return()` (never `esp_camera_fb_get()` directly). These **never hold a lock across `fb_get()`** — a tiny critical section only guards a `recovering` flag (new grabs bail so none enter `fb_get()` during a deinit), an `inflight` count (grabs inside `fb_get()` or holding an un-returned frame), an `attempts` counter, and the last-good-frame timestamp. The `cam_wd` task checks every 2 s and declares a stall when no good frame has arrived for >5 s **while consumers are actively grabbing** (attempts advancing or a grab in flight). If nobody is grabbing, the heartbeat is stale but the camera is merely *idle* — left alone. Crucially the watchdog does **no probe grab of its own**, so a spinning camera can't wedge the watchdog too.

**Startup ordering & priority (the fix for "watchdog never started").** `camera_watchdog_start()` runs right after `camera_init()` and **before** `wifi`/`web`/`motion` in `main.c`; rollback-validate and "boot complete" also run before `motion_start()`, which goes **last**. So everything critical is up before the one task whose grab loop can spin on a broken camera. The `cam_wd` task runs at **priority 6 — above the motion task (4)** — so it stays schedulable to detect and recover even while a grab spins CPU-bound.

**Recovery.**
- **Soft re-init (implemented).** Set `recovering` (new grabs bail), drain `inflight` (bounded 2 s), `esp_camera_deinit()`, hold **XCLK low ~150 ms** to let the sensor PLL settle, re-init. Clears ESP32-side LCD_CAM/DMA latches, XCLK glitches, and the `fb_get()`-returns-`NULL` latch. Counted + timestamped.
- **Undrainable wedge → fault (implemented).** If `inflight` won't drain (a grab is stuck spinning inside the driver), `deinit()` would crash that task, so recovery **cannot proceed safely** — it returns `ESP_ERR_INVALID_STATE` and the watchdog raises `camFault` and backs off. Auto-reboot is *deliberately not* used: field evidence shows a full reboot doesn't clear the sensor-core latch, so it would only drop recordings for nothing.
- **Repeated failure → fault (implemented).** If three soft re-inits in a row don't bring frames back, set `camFault` and back off. Either way the fault is surfaced loudly (Debug tab + `/api/sysinfo`) so the operator knows a manual power cycle is required.

**Telemetry.** `/api/sysinfo` exposes `camRecoveries` (successful re-inits since boot), `camRecoveryAgo` (seconds since the last, −1 if none), `camFault` (bool), and `socTempC` (ESP32-S3 on-die temperature — a proxy for whether the box is running hot, for the overheat-vs-connection diagnosis; the sensor is the SoC die, not the camera). The Debug tab shows "Watchdog recoveries", a color-coded "SoC temperature", and a red "Camera fault" row when set.

**Tier 2 — hardware power-cycle (NOT implemented; requires a HW mod).** The guaranteed fix for the analog-core latch is to cut and restore the sensor's power, reproducing the battery pull in firmware. The reference board (`BOARD_ESP32S3_CAM_GENERIC`) has **`CAM_PIN_PWDN = -1` and `CAM_PIN_RESET = -1`** — neither line is wired to a GPIO, so firmware has no power lever today. Two possible mods, in increasing reliability:
  1. **Wire PWDN** to a spare GPIO and set `CAM_PIN_PWDN`. On many OV2640 modules PWDN gates the internal regulators; toggling it *may* be enough. Cheapest (one wire), not guaranteed.
  2. **MOSFET / load-switch on the camera VDD rail** driven by a spare GPIO (P-FET high-side switch or a load-switch IC). Literally power-cycles the module — guaranteed to clear the latch.

  Once either lever exists, tier 2 slots into `camera_recover()` between tiers 1 and 3: assert power-off → wait ~300 ms → assert power-on → re-init.

---

## 4. WiFi Configuration (First Startup)

Identical in design to the RemoteStart project's provisioning (its FSD §4 / `main.c` WiFi section), reimplemented in this codebase:

1. On first power-up — or any boot where NVS holds no WiFi credentials — the unit opens a SoftAP config portal:

   | AP Name | Password |
   |---|---|
   | `BirdBox-Config` | `birdbox1234` |

2. The portal page (served at the AP's root, `192.168.4.1`) offers a **WiFi network scan** — the user picks their SSID from the scanned list (or types a hidden one) and enters the password — and an **IP mode**: **Automatic (DHCP)**, the default, or **Static IP** with address, subnet mask, gateway and DNS. Static fields are validated as IPv4 before anything is saved. The setup network starts on the channel of the strongest network in range, so joining the home network normally does not move it, and the phone stays on the setup page. The setup network is a captive portal: a DNS server answers every name with `192.168.4.1`, and any unknown path (including the phone's connectivity probes) redirects to the setup page, so the phone offers the sign-in page on its own.
3. Credentials are URL-decoded and saved to NVS (`ssid`/`pass` in the `birdbox` namespace). The unit joins the network with them to verify, and the portal page shows the address it received (`Your BirdBox is at http://<ip>`). The SoftAP stays up while the page is open. The unit does not reboot on a timer: it reboots when the user presses **Reboot now** (`POST /api/portal-confirm`), or when no page has polled `GET /api/portal-status` for ten minutes. A stored network that becomes reachable while the portal is open does not reboot the unit. With a static address the page shows the submitted address and the **Reboot now** button as soon as the unit accepts the save, without waiting for the verify; with DHCP it shows the leased address once the verify reports it. A save the unit rejects (for example an invalid IPv4 address) is shown on the page with the unit's message, and the form stays available. A phone that rejoins the home network drops the setup page, so the page also reads the status from `http://birdbox.local/api/portal-status` (cross-origin, `Access-Control-Allow-Origin: *`, that reply only) and shows the address from there. The page also names `http://birdbox.local/` for when the phone is back on the home network.
4. Boot-time connect: 15 s timeout / 5 retries. On failure **with stored credentials**, the unit reopens the portal *in APSTA mode* while continuing to retry in the background (a nest box may be at the edge of range; the portal must not permanently strand a temporarily-offline unit). Once connected the first time, in-service disconnects retry indefinitely and never reopen the portal (RemoteStart v1.25 lesson).
5. A **WiFi tab** in the normal web UI (always available, not just first boot) allows changing SSID/password and choosing **DHCP or static IP** (IP/mask/gateway/DNS, server-side IPv4 validation, invalid saved config falls back to DHCP) — the RemoteStart v1.37/v1.38 design.
6. Credentials reset: the **BOOT button (GPIO0)** is read once the app starts, in `wifi_start()` about 2–3 s after power-up. The button must be **released** while the chip starts; if it is held at power-up the ROM enters download mode and the app never runs. So: plug in, wait about 1 s, then press and hold BOOT for about 8 s. If it is still held at the check, the NVS WiFi namespace is erased (the IP config with it) and the portal reopens. Releasing early cancels the erase.
7. `WIFI_PS_NONE` and max TX power from day one (RemoteStart v1.32 lesson — modem-sleep latency ruins HTTP streaming), and `httpd` with `lru_purge_enable = true` and handler-count headroom (v1.35/v1.27 lessons).

### 4.7 Alternative network (alt1) & failover

The device stores **two** networks: a **primary** (`ssid`/`pass`) and an optional **alternative "alt1"** (`ssid2`/`pass2`), both configured from the WiFi tab (each with its own scan-and-pick). This covers a box that can see two APs (e.g. a house AP and a garden repeater on a different SSID), so it isn't stranded when one is down or out of reach.

- **Boot:** with two networks stored, the box scans for each one first and tries the **strongest** first, the primary favoured by a 5 dB bonus (a tie goes to the primary). Each network gets 15 s. A network not seen in the scan goes last, in slot order. If none connects, the box opens the portal, which keeps retrying **both** networks, alternating each 60 s cycle.
- **In service:** after 5 consecutive reconnect failures on the current AP, fail over to the other stored network, and keep alternating — so the box latches onto whichever AP is actually present as it roams or as APs come and go. Never reopens the portal once ever-connected.
- **Shared IP setting:** the DHCP-or-static IP configuration (§4.5) applies to **whichever** network connects. A single static address is only valid if the primary and alt1 are on the **same subnet**; for APs on different subnets, use DHCP. The WiFi tab states this.
- **Visibility:** the WiFi tab shows the currently-connected AP, the device's current IP address, and both configured SSIDs (`GET /api/wificfg`, passwords never exposed); the Debug tab's WiFi Link section shows the connected network name (`apSsid` in `/api/sysinfo`).
- **Editing:** saving with `slot=1` and a blank SSID removes alt1. The boot-button reset (§4.6) erases both networks. Passwords are write-only — the tab shows SSIDs but never pre-fills passwords.

**Signal-based preference.** Failover alone only reacts to total failure, which leaves the common bad case untouched: a connection that works but is awful. A box sat on a −85 dBm AP at 2.9 KB/s for hours while a −58 dBm one was in range, because nothing was failing; failover also never returns to primary once it has moved off. The box therefore re-evaluates periodically and moves to a materially stronger stored network.

The check runs every 5 minutes. Each network's RSSI is an exponentially weighted average (30 % new sample), so one noisy scan cannot decide. The candidate must beat the current network's average by 6 dB on 2 consecutive checks, so a sustained advantage moves the box within about 10 minutes. Going back to the network the box just left needs 10 dB. A link averaging below −85 dBm is failing, and a qualifying candidate moves it on the first check. After any switch a 60-minute cooldown applies, which together with the wider return margin prevents ping-pong. Never runs while streaming or mid-OTA. If the better-looking network will not accept the connection, the box returns to the previous network immediately rather than waiting for ordinary failover. Inert unless two genuinely different SSIDs are stored — both slots holding the same name is a real configuration and switching between identical configs is churn. The decision logic is pure C (`wifi_pick_core.c`), unit-tested in `test/host`.

### 4.8 mDNS — `http://birdbox.local/`

The unit runs an mDNS responder (`espressif/mdns`) once STA-connected, so the UI and OTA are reachable by name instead of by whatever address DHCP handed out (the reference unit has changed subnets before):

- **Hostname:** `birdbox` (compile-time `MDNS_HOSTNAME` in `version.h`) → `http://birdbox.local/`. The same name is also set as the **DHCP hostname**, so the box appears as "birdbox" in router client lists (and routers that publish local DNS names resolve it LAN-wide).
- **Service advertisement:** `_http._tcp` port 80, instance "BirdBox camera" — network/Bonjour browsers list the device.
- **Best-effort:** mDNS start failure logs a warning and never blocks bringup; the IP path is unaffected. Not started in portal mode (the portal has its own fixed `192.168.4.1`).
- **Scope caveat (by design of mDNS):** name resolution is same-subnet multicast; a client on a different subnet needs the router to reflect mDNS, or uses the IP / router DNS name. Client support: Windows 10+, macOS, iOS, Android 12+ resolve `.local`; older Android may not.

### 4.9 Radio power

The WiFi tab has a **Radio Power** control that sets the station's maximum transmit power. The choices are **Full (21 dBm, default)**, **17 dBm**, **13 dBm**, **10 dBm** and **7 dBm**, stored as the setting `wifi_tx_qdbm` (esp_wifi units of quarter-dBm: 84, 68, 52, 40, 28). A value outside that list is ignored at load and refused by the API.

- **Why it exists:** each radio transmit draws a current spike. On a supply that sags under that spike, the link stalls and retries, which shows as slow round trips with a strong signal and no disconnects. A lower step reduces the spike at the cost of range, so the control is the field test for that failure.
- **Effect:** applied at boot from the setting, and immediately on change (`POST /api/wifipower`, form field `txpow=`). It does not reboot and does not drop the connection. The WiFi tab shows the saved step, and `GET /api/wificfg` reports it as `txPow`.
- **Default:** Full. A box is never moved off full power unless the operator selects a lower step.

---

## 5. Web UI

Single-page UI embedded in firmware (no filesystem-served assets, no CDN), tab bar following the RemoteStart standard:

**Live | Gallery | Stats | Settings | Maintenance | Debug | WiFi | OTA Update**

The page header shows the firmware name, the running version and the device's current IP address (after the version, on every tab), so the unit being looked at can always be identified by address. The Stats and Settings menus in the top bar are dropdowns: opening one closes the other, and a click anywhere else closes both.

- **Live** — MJPEG stream, snapshot button, current motion-detection state indicator, quick rotation toggle (mirrors the Settings tab's rotation field).
- **Gallery** — §3.4 browsing/labeling.
- **Stats** — §3.4 charts; the day view opens with a line stating the day's motion visits, how many were classified and how many were not; plus the Reset Statistics button (confirm-gated, under Maintenance, not on the Statistics page) that starts a new window from now; saved photos are unaffected. The Statistics page has a Refresh statistics button that reloads its figures without leaving the tab. The Stats item in the top tab bar is a menu with two views: **Day statistics** holds the per-day and per-species charts and table described above. **Year statistics** lists every species the location has recorded in a chosen calendar year (the picker defaults to the current year, with an *All time* option), with columns Species, Visits, First seen, Last seen and an *iNat* link to that species' iNaturalist taxon page, found in the browser the same way as the Live view's species card (a species search, then the matching name; no link when nothing matches). Clicking a species shows its two best visits as thumbnails, also shows the Live view's reference card to the left of the two photos (above them, with the photos at full width, on a window narrower than 560 px), at the same size and with the same minimize control; clicking the card's name opens the Live view's species panel, and clicking a thumbnail opens every frame of that visit. Best means human-confirmed first, then classifier confidence, then the newer visit. This view reads the complete visit-log history, not the recent-days window of the charts, and the Reset Statistics point does not affect it.
- **Settings** — placement mode (nest box/feeder), motion sensitivity, camera mount distance (close/medium/distant, §3.1), capture count/interval, cool-down, confidence threshold, species set (global / Northern-Europe filter, §3.2.1), retention cap, stream quality, camera resolution (HD or SXGA, reboot to apply), contrast, image rotation (0/90/180/270, mount-correction), species-model region (§3.2), timezone, NTP server, IR LED mode (off/auto), and a System Monitoring section carrying the Home Assistant / MQTT settings (§13), and a Night Sleep section (§14). The Settings tab in the top bar is a menu like Stats, with **Settings** (the everyday controls) and **Advanced settings**, which holds the cloud keys, camera tuning, image and stream options, storage, NTP and the iNaturalist session fields, under a warning. Hiding a control changes only the page; saved values are unchanged.
- **Maintenance** — destructive whole-day operations, kept out of the Gallery so they cannot be hit by accident while labelling: pick a day, then delete its photos or wipe it (photos + visit-log rows). Also the confirm-gated factory reset, which erases settings, the saved WiFi network and the stored credentials but never touches the card.
- **Debug** — System card (free heap + low-water mark with age, uptime, WiFi reconnect count + last-reconnect age), WiFi Link card (RSSI/channel/own MAC), SD card status (size/free/health), camera sensor status, last-inference timing.
- **WiFi** — §4 step 5, plus a Reboot Now button.
- **OTA Update** — §8. When a newer release exists, the header shows a clickable *(update available vX.Y.Z)* note after the running version; clicking it opens this tab.

All settings persist in NVS and apply without reflashing; settings that require a restart (camera resolution) say so and offer the reboot.

---

## 6. REST API

> Every diagnostic field — what it measures, a healthy value, and what a bad one indicates — is documented in [`docs/TELEMETRY.md`](docs/TELEMETRY.md). Several of these fields are snapshots rather than live values, and reading one as the other has caused wrong conclusions; the reference is explicit about which is which.

All UI data flows through JSON endpoints, so the device is scriptable/integrable (Home Assistant etc.) without scraping:

| Endpoint | Method | Purpose |
|---|---|---|
| `/api/status` | GET | Current state: motion, last event, species, SD/heap/WiFi summary, daily update-check result (§8). `proto` is an experiment tag, empty on release builds |
| `/api/sysinfo` | GET | Debug-card data (heap, heapMin+age, uptime, reconnects), and the since-boot and today worst cases and day counts (§13) |
| `/api/inat/daily` | GET | Today's iNaturalist counters: `day` (YYYY-MM-DD, empty before SNTP), `calls` (CV requests sent), `uploads` (frames uploaded), `events` (live motion events scored by iNat), `declined` (events iNat could not confirm). Counted from the live path only; recheck is not counted. Reset at local midnight and at reboot |
| `/api/stats/best?year=YYYY` | GET | Best visits per species for one calendar year (`year=0` or omitted: all time). Each species carries its visit count, first and last seen (`first`, `last`, synced timestamps only), up to two visits (`f` image, `ts`, `pct`, `c` confirmed) and the years that have a visit log. Streamed; `400` for a year outside 1970–2999 |
| `/api/coredump` | GET | The kept panic core dump as a raw `application/octet-stream` download (decode with `idf.py coredump-info`); `404` + `{"present":false}` when none is stored (§8) |
| `/api/coredump/erase` | POST | Clears the stored core dump so the next panic is kept (§8) |
| `/api/events?date=&species=&page=` | GET | Paged visit log |
| `/api/events/<id>` | PATCH / DELETE | Correct species label, favorite, delete |
| `/api/event?f=<frame path>` | GET | Every frame of the visit that frame belongs to (any frame of it, not only the first) |
| `/api/stats/daily`, `/api/stats/species`, `/api/stats/hourly` | GET | Chart data |
| `/api/days[?names=1]` | GET | Capture days with per-day capture counts (cached, §3.4); `names=1` returns dates only |
| `/api/stats/reset` | POST | Set the statistics reset point to now: Stats count only later rows; the visit logs and photos are kept |
| `/api/captures/delete` | POST | Bulk-delete photos: `date=` + `files=a.jpg,b.jpg` (multi-select) or `all=1` (whole day); add `stats=1` to also wipe that day's visit-log rows |
| `/api/capture` | POST | Manual snapshot now |
| `/api/settings` | GET / POST | Read/write settings. POST also restores a backup: when the file carries `ipmode`, the address is applied too (`static` with its ip/mask/gw/dns, or `dhcp`), and the box reboots onto it only if it changed. An invalid static address in a backup is ignored |
| `/api/settings/export` | GET | Downloads the settings as a restorable file. Secrets (API keys, passwords) are left out. It includes the address mode and the static IP fields |
| `/api/ha-status` | GET | Live state of the Home Assistant MQTT client: enabled, connected, updates sent, last error (§13) |
| `/api/night` | GET / POST | Night-sleep state (mode, asleep, seconds asleep, last luma); POST wakes now and holds off re-sleeping (§14) |
| `/api/ipconfig`, `/api/ipconfig/save` | GET / POST | DHCP/static IP (RemoteStart design) |
| `/api/wifipower` | POST | Radio transmit power step, form `txpow=` (84/68/52/40/28), applied at once (§4.9) |
| `/api/reboot` | POST | Reboot |
| `/stream` | GET | MJPEG live stream |
| `/captures/...` | GET | Static serving of stored JPEGs from SD |
| `/ota/upload` | POST | Raw `.bin` firmware upload (§8) |
| `/api/classify` | POST | Classify a posted JPEG now — top-3 + decision (§3.2) |
| `/api/classify-file?date=&f=` | GET | Re-run species ID on a saved Gallery photo, read from SD (§3.2) |
| `/model/upload?name=` | POST | Install a model/labels file into `/sd/model` (§3.2) |

No authentication in v1 (LAN-only device, same posture as RemoteStart); an optional basic-auth password is a v2 candidate and noted in §11.

---

## 7. Storage

- **microSD (FAT32)**: captures (`/captures/YYYY-MM-DD/`), visit logs (`/log/visits-YYYY-MM.csv`), optional model file (`/model/`). The device boots and runs without an SD card — live view still works; capture/history features show a clear "no SD card" state instead of failing silently.
- **The card can be backed up over HTTP, without pulling it.** `GET /api/backup/logs` streams the whole `/log` folder, and `GET /api/backup/captures?day=YYYY-MM-DD` streams one day of captures, each as a plain USTAR tar (captures are already compressed JPEGs, so nothing is compressed). Files go out one at a time, header then bytes then padding, in fixed-size chunks, so nothing is buffered whole. The SD writer lock is not held across the transfer, so a slow client never stalls capture or classification; the cost is that a file being written during the copy may be captured in an intermediate state, and the archive stays well formed regardless. The transfer runs on its own task, so the web interface stays responsive during a long download; one backup runs at a time, and a second request is refused. The backup only reads, and the Maintenance tab has the buttons. For a full archive of a large card, a card reader is faster than the Wi-Fi path, and the card is the authoritative copy.
- **The card can be erased from the unit.** Maintenance has an erase action that removes every photo, the visit logs (including backups) and the per-frame ROI logs, and drops every cached statistic, so the Stats and Year views both empty at once. It keeps the SD self-test history and the settings. It is guarded by a typed ERASE confirmation and refused while an event is being saved or identified, or while a backup runs. It cannot be undone.
- **NVS**: WiFi credentials, IP config, all §5 settings, favorite-species list.
- SD writes are sequenced through a single writer task (camera capture, log append and HTTP static serving must not interleave mid-file).
- On a 1-bit SDMMC bus the board map may name a **DAT3 pull-up pin**, which the mount pulls high before probing. The card latches DAT3 at reset to choose SD or SPI mode, and the IDF driver only pulls up CMD and D0 below a 4-bit width, so a floating DAT3 can leave a perfectly good card refusing `send_op_cond` — which presents as an empty slot, not as an error. The pin is named per board because it is only safe to drive where the wiring says so.

---

## 8. OTA Updates

- Web-based OTA (OTA Update tab): upload a `.bin` from the browser, RemoteStart-style, with bounded `httpd_req_recv()` retries (v1.5 lesson) and dual OTA partitions with rollback on boot failure.
- **Panic core dump is kept.** A panic writes a core dump to a 256 KB `coredump` partition (`partitions-esp32s3.csv`). The firmware does not overwrite it, so the first panic since the last erase survives reboots. It is read with `GET /api/coredump` and cleared with `POST /api/coredump/erase`. The dump is only decodable with the ELF of the release that panicked, so each release's `build/BirdBox.elf` must be kept with it.
- **The partition table changes only by serial flash.** OTA writes the app slots and nothing else. A release that changes `partitions-esp32s3.csv` must be flashed over USB with the table, and it cannot reach a unit by OTA alone.
- Release binaries are produced by CI (§9) so open-source users never need an ESP-IDF toolchain to stay current: download `birdbox-vX.Y.Z.bin` from GitHub Releases → OTA tab → upload, or let the device fetch and flash a chosen release itself (*Flash from GitHub release*, repo-locked to this project's release URLs).
- **Manual-focus aid (§5).** For a fixed-focus module, the operator turns the lens by hand and needs to see when the image is sharp. The sensor has no phase-detect pixels, so there is no split image; the aid is contrast-based. `GET /api/focus-crop?x=&y=&w=&h=` takes a box in per-mille (0..1000) of the frame, grabs one frame, decodes it at full resolution, and returns the box cropped with no resampling as a JPEG (quality 90, `Cache-Control: no-store`). The sharpness score for that box is in the `X-Focus-Score` header. With `json=1` it returns only `{"score","w","h"}`, so a live meter can poll cheaply. The score is gradient energy over local contrast (blur lowers it; a change in brightness or contrast does not), scaled 0..999. It is relative: compare values for the same box within one run. The endpoint writes nothing to the SD card. A box under 16 px on a side, or outside 0..1000, is refused with 400; no camera gives 503. The aid is a panel in **Settings → Advanced settings**, under the focus controls: "Take snapshot" loads one full frame, the operator drags a box on it, and the page polls the box every 1.2 s, showing the crop enlarged with nearest-neighbour scaling, the current sharpness and the peak since "Reset peak". The whole-frame snapshot (`/api/focus-crop?x=0&y=0&w=1000&h=1000`, no json) returns the camera's own JPEG unchanged, so it takes as long as a capture. A box is decoded from the full frame at native resolution and is limited to frames that fit in 4 MB of RAM: at HD this works, at QSXGA a box request is refused with 413 and the page says to use HD or select a smaller area. The page polls only while the panel is visible and never opens a second live stream. While the panel is open the OV5640's exposure and gain are held (`POST /api/focus-lock?on=1`, register 0x3503 bits 0 and 1), so a focus sweep is not read as a change in light. The lock lapses by itself 60 s after the last crop request, and the page releases it (`on=0`) when the panel hides; the Live view therefore returns to auto exposure within seconds of leaving Settings, or within a minute if the browser is closed. The lock is re-applied after a camera recovery. OV5640 only (400 on the OV2640).
- **Chip temperature and heat limit (§5).** The SoC temperature is shown on the Live view's status bar, on its own line, as `chip NN.N °C`: amber from 75 °C (warm), red from 80 °C (hot). When the chip reaches 80 °C the live stream is paused: `GET /stream` is refused with 503 and `{"error":"chip hot, stream paused","tempC":...}`, and a stream already running is ended, checked every 2 s. It resumes only once the chip falls below 77 °C, so it does not flicker around one threshold. The level is `tempLevel` on `/api/status` (0 ok, 1 warm, 2 hot) with `tempC`. Motion detection is not paused. While the chip is warm, a stream is capped at 2 fps (§3.3), and the status line adds `· stream reduced to 2 fps` when that cap is in effect. The Live view does not retry the stream while the chip is hot, and reconnects on its own once it cools.
- **Night mode on the Live view (§5).** While night mode has the camera asleep, `GET /stream` answers 503 with `{"error":"night mode"}`, and `GET /api/status` reports `camAsleep`. The Live view then says "Night mode" instead of "Camera stream unavailable", and does not retry the stream until the camera wakes.
- **Daily update check.** Once a day the device asks the GitHub API for this project's latest published release and compares its tag with the running version. A release counts only if its tag is plain `X.Y.Z` semver and it carries a `.bin` asset (the OTA tab can flash nothing else). The result is reported on `/api/status` as `latest`, `updAvail`, `updAgeS` (seconds since the last successful check, -1 if none yet) and `updErr` (last failure tag: `net`, `hNNN`, `parse`, `nobin`); the OTA tab shows it as a status line, and the header carries the update note (§5). The check only notifies — it never downloads or flashes. It waits for WiFi and a real clock (TLS cannot verify a certificate on the pre-SNTP clock), stays clear of classification and of a firmware write, retries hourly after a failure, and keeps its timestamps in RTC memory so night mode's deep-sleep wakes (§14) do not re-check each time. The request sends no device data: no version, no identifiers, just a generic User-Agent.

---

## 9. GitHub, CI & Open-Source Deliverables

- **Repository:** GitHub, public when ready for release. Layout:
  ```
  BirdBox/
  ├── FSD_BirdBox.md          # this document — the clean current specification
  ├── FSD_BirdBox_CHANGELOG.md # the change record, one entry per functional change
  ├── README.md               # user-facing: hardware list, wiring, flash & first-boot walkthrough
  ├── LICENSE                 # MIT
  ├── main/                   # ESP-IDF app (C)
  ├── components/             # esp32-camera, esp-dl model runner
  ├── docs/                   # enclosure/mounting notes, model-swap guide
  └── .github/workflows/      # CI
  ```
- **CI (GitHub Actions):** every push runs the host unit tests (`test/host`, built with AddressSanitizer and UBSan), builds the firmware with the pinned ESP-IDF version for esp32s3, and syntax-checks the web UI's inline JavaScript in the built image. A `v*` tag additionally publishes the GitHub Release, and only when all of that passed: the tag must match the firmware version, the release notes are taken from the changelog entry for that version (a tag without one fails), and the built `.bin` is attached. Releases are made only this way, never by hand.
- **Versioning:** `FIRMWARE_VERSION` in `version.h`, semver; FSD changelog is the change record.
- **Open-source posture:** issues/PRs welcome; docs must be good enough that a stranger with the listed hardware succeeds without asking. Community label corrections (§3.2) may be pooled via voluntary GitHub issue uploads to retrain the regional models — no telemetry, ever, and nothing leaves the device automatically.

---

## 10. Development Environment

- ESP-IDF v6.x on Windows (`idf.py build/flash/monitor`), same toolchain installation as RemoteStart/esp32_clock.
- `idf.py set-target esp32s3` for the primary board.
- `sdkconfig.defaults` per target committed to the repo (PSRAM enabled, camera, FATFS long filenames, httpd tuning per §4.7).

---

## 11. Non-Goals (v1) & Future Candidates

**Out of scope for v1:**
- Cloud services, accounts, or any off-LAN access built into the device (§3.3).
- Audio capture / birdsong identification.
- Battery/solar power management and deep-sleep operation (PIR wake groundwork is laid, §3.1).
- Video with audio; H.264 encoding.
- Web UI authentication.

**Likely v2 candidates:** basic-auth for the web UI, birdsong ID (I2S microphone), battery/deep-sleep mode, MQTT publishing for Home Assistant, multi-camera aggregation page.

**Deferred species-ID options (analysed with DetectEnhance2 / v1.33, deliberately not implemented — revisit with field data from the new `roi`/`top3` visit-log columns):**
- *Score-averaging ensemble across best-of-N frames:* instead of keeping the single most confident frame's result, accumulate the per-class scores across all N zoomed frames and decide on the average (standard ensembling; 965 int sums, trivial memory). More robust to one lucky/noisy softmax, but it changes decision semantics (confidence values shift relative to the user's threshold) and needs validation against real visit data before replacing max-pick.
- *Bilinear resize of the 224×224 model input:* the crop currently uses nearest-neighbor, which is blocky when the ROI upscales. Largely mitigated by the ROI-aware decode scale (v1.33); worth ~a few % accuracy at most, cheap to add if inference quality still lags.
- *Adaptive per-pixel motion threshold:* `PIX_DIFF_THR` is fixed at 25 gray levels; sensor noise rises at dusk/dawn, so a noise floor estimated from quiet frames (e.g. `thr = max(15, 3×mean|cur−bg|)`) would keep trigger behaviour consistent across lighting. No field evidence of a problem yet — implement only if false triggers/misses correlate with light level.

---

## 12. Acceptance Criteria (v1)

**Status: all seven criteria below met and verified live on the reference unit as of firmware 0.18.0 / FSD v1.21 — v1 is functionally complete.** Ongoing work past this point (region filter, resolution/contrast, Gallery cleanup tools, etc.) refines v1 rather than closing a gap in it.

1. Fresh flash → `BirdBox-Config` portal → scanned SSID selected → device on home WiFi in under 3 minutes, no toolchain needed.
2. A bird landing at the feeder produces exactly one visit event with ≥ 1 sharp full-res JPEG on SD and a visit-log row.
3. A common regional species in good light is correctly top-1 identified ≥ 70 % of the time; low-confidence events say "Unidentified bird", never a confident wrong guess above threshold.
4. Live stream viewable in a browser while captures continue to be recorded.
5. Stats tab correctly aggregates a week of real events by day, species and hour.
6. OTA from GitHub Release binary succeeds and survives a mid-upload abort without wedging the web server.
7. Device runs ≥ 7 days unattended with no reboot, no heap-low-water regression, and survives router reboots (indefinite reconnect).

---

## 13. Home Assistant Integration

The box reports its own health to Home Assistant over **MQTT**, so a deployed
unit can be watched from the same dashboard as the rest of the house instead of
by opening its web UI. Off by default; nothing is published, no client is
created and no socket is opened until it is enabled.

**Transport.** Plain MQTT to a broker on the LAN (the Mosquitto add-on), with
broker address, port (default 1883), username and password configured in the
UI. A blank username means an anonymous broker. This is a LAN-local
integration and carries no TLS, the same posture as the rest of the web UI.

**Discovery.** The box publishes Home Assistant **MQTT Discovery** configs, so
HA creates every entity by itself and no YAML is written by hand. Discovery
messages are **retained** (HA rebuilds the entities after a restart without the
box being present); the state message is **not** retained, so a restarting HA is
never handed a stale reading as if it were current. All entities carry one
device block and collapse into a single **BirdBox** device whose configuration
URL links back to the box's own web UI.

**Stream sessions.** The state message carries the number of live-view stream
sessions in use (`stream_used`, out of two), published as the **Stream sessions
active** entity, so a trend shows how often a viewer holds a slot.

**Update model.** One state topic for the whole box, not one per entity: every
entity's discovery config points at the same topic and selects its own field
with a `value_template`. Nineteen entities therefore cost **one** publish every
**60 seconds** rather than nineteen.

**Availability** is a **last will**, not a goodbye message. A bird box loses
power or WiFi far more often than it shuts down cleanly, so "offline" comes
from the broker noticing the box stopped answering.

**Published set** — diagnostics: SoC temperature, WiFi signal, free heap, free
internal RAM, largest internal block, free PSRAM, uptime, SD free, SD used,
WiFi reconnects, firmware version, IP address, SD-card and camera health.
Operational: capture events, motion triggers, the last identified species and
its confidence, and a motion binary sensor. Night sleep (§14) reports its state, the reason an
enabled box is still awake, whether the sensor is powered and how long it has
been asleep, so dusk and dawn transitions are visible and alertable in HA with
history rather than only by polling the box. Camera health is reported as a
`problem` binary sensor (auto-recovery gave up, needs a power cycle) plus a
recovery counter — a climbing count is the early warning that shows up long
before a hard fault, and nightly sleep/wake cycling is new stress on that path.
**Bird visits.** One cumulative `total_increasing` sensor counts every visit (every logged event except a confirmed "no bird"), so Home Assistant's statistics engine can derive visits per day or week. Each visit's **own outcome** rides on it as attributes — its species, or *unclassified*, and its confidence — so hovering a point on the history shows which bird that visit was. That outcome is never the last identified species: an unclassified visit does not change that sensor, and attaching it would label the visit with an earlier bird. The count is read from the **visit log**, not tallied as events happen: relabelling a bird in the Gallery rewrites the log, and a live counter would never see the correction. Re-reading also makes the total survive reboots without persisting anything. The log is re-read on a 15-minute cadence and **immediately after each new visit**, so the count moves in the same state message that carries that visit's outcome; the Stats cache keeps that read to today's file. The confirmed false-positive total is published alongside as the honest measure of detector noise. Per-species sensors are not published; any left on the broker by an earlier design are removed.

Motion cluster telemetry (§3.1) is published too — last cluster size, the
current cap, the oversized-rejection count and the largest rejected cluster —
because the useful diagnostic is a TREND: rejections climbing while triggers
stay flat means the cap is too low for the mount and the box is discarding real
birds as wind.
A camera that is deliberately asleep is NOT reported as a fault, or HA would
raise "camera disconnected" every night. An unavailable on-die temperature sensor is
**omitted** from the message rather than published as its `-1000` sentinel, so
HA shows "unknown" instead of drawing a cliff through the history graph.

**Forgetting credentials.** The broker password is write-only in the settings API and present-only on save (blank means "keep the stored one"), so clearing the **broker address** and saving is what forgets the stored username and password — otherwise a stored secret would be unremovable short of a factory reset.

**Failure posture.** The client starts **last** in the boot sequence, after the
image has already cast its OTA rollback vote (§8), so an unreachable broker or a
bad credential can never cost an otherwise-good image its validation. Losing the
broker degrades to "no telemetry" and never affects detection, capture or
classification. Because MQTT otherwise fails silently — a wrong password simply
means entities never appear — the Settings tab exposes the live client state
(connected, updates sent, or the specific error) behind a **Check connection**
button.

---

## 14. Night Sleep

There are no birds at night, so detection, capture, identification, the iNat
calls and the illuminator are all waste after dark — along with the heat they
make. The box therefore stops working when its own view goes dark, and resumes
by itself at dawn. On by default (pause mode, the field unit's setting since v3.71).

**The trigger is what the camera sees, not a clock — and it is CONTRAST, not
brightness.** Mean brightness is useless outdoors: AGC's job is to drive it to
a target, so it holds near 140 as the light fails and only collapses once the
sensor runs out of gain. A dusk frame too dark to photograph measures a HIGHER
mean than noon. Amplifying a dark scene amplifies its noise too and leaves the
frame flat, so contrast separates cleanly: 48-60 in real light, 12-18 at
unusable dusk, ~0 in true dark. The OV5640's auto-gain is capped at 4× (1.5.21), so a dark room reads as noisy-but-dim rather than as contrast: at the sensor's 15.5× power-on default, amplified noise alone pushed the reading into the bright range. A frame is called dark only if it is also
without highlights, so a flat but genuinely lit scene — a blank wall, fog,
snow — is not mistaken for night. The same hysteresis drives the illuminator. No location, no clock and no sunrise table
are required, so a shaded or north-facing site behaves correctly and nothing
needs re-tuning as the seasons move.

**Sleeping and waking are deliberately asymmetric, and that is the whole
design.** Going to sleep is driven by a continuous, free measurement. Waking
cannot be: pausing detection stops the frame grabs that produce that
measurement, and powering the sensor down makes it absolute — the box has
switched off the eye that would see dawn. Waking is therefore a timed **probe**:
power the camera, discard the AEC warm-up frames, take one reading, then either
resume or go back to sleep. The probe costs about a second of camera time per
interval (default 10 minutes, so well under 1 % duty cycle), and dawn takes
roughly half an hour, so it is caught comfortably inside the useful window.

**Three levels**, because mains and battery want opposite answers:

| Level | Behaviour |
|---|---|
| **Stay online** (default) | Never sleeps. |
| **Pause detection, camera off** | Detection stops and the sensor is powered down. The web UI, live view state, OTA and Home Assistant all stay up, so the box is always reachable. |
| **Deep sleep** | ESP32 deep sleep between probes. Saves far more, but the box leaves the LAN between wake windows — only worth it on battery or solar. |

On this SoC a deep-sleep wake is a **reset**, not a resume, so every probe wake
is an ordinary boot that brings WiFi, the web server and Home Assistant up by
itself. The box is therefore reachable for a window on each wake and only
returns to sleep if it is still dark. The cost is that a wake pays a full
bringup — NTP resync, SD remount, camera init.

**Safeguards.** The box never sleeps out from under a live stream viewer or an
OTA in flight. A grab wedged in the driver cancels the sleep rather than
deinitialising underneath it. A failed decode counts as *inconclusive*, not as
darkness, so a transient error cannot extend the night. A manual **Wake now**
holds off re-sleeping, so inspecting the box after dark does not fight the
scheduler. And because a blocked view — snow, a leaf, a bird roosting on the
lens — reads dark forever, the box force-wakes after **14 hours** asleep and
stays awake for a snooze period, so a stuck reading self-heals daily instead of
costing a season. That backstop is a maximum sleep duration rather than an
almanac sanity-check on purpose: at the latitudes this project runs at, real
polar nights make "the sun must be up by now" simply false for weeks.

**A camera re-init resets the sensor, and cached settings must notice.** Every
initialisation — boot, watchdog recovery and night wake alike — returns the
sensor to a known baseline, notably with fast shutter off.
`camera_init_generation()` increments on each one, and any module caching sensor
register state re-applies on a change. Without that, a cache describes a sensor
that no longer exists: the box metered the night with full auto exposure while
believing it had a short one, read the dark as bright, and inverted its own
night schedule.

**The wake probe settles until its reading converges**, not for a fixed time. A
freshly woken sensor is still hunting, and a fixed ~1 s under-reads: a dawn
probe measured 70 where the settled detector measured 105 on the same scene.

**Pausing must never blind the sensor that ends the pause.** Night sleep owns its own pause flag, separate from the maintenance toggle, so two independent reasons to stop detecting cannot overwrite each other. A pause must also not blind the reading, so a maintenance-paused loop keeps taking one ambient sample per pass. A NIGHT-paused loop does not: there the night task owns the measurement through its wake probe, and exactly one task may decode a frame at a time, because the decode buffers are shared. Entering a night pause also switches the illuminator off, since the only code that drives it is the paused loop. Without that, a pause freezes the ambient reading and the box can never notice the daylight that would end it. The awake state is re-asserted on every scheduler pass, so a disagreement between the pause flag, camera power and this module's own state corrects itself within one tick rather than latching.

**Interaction with the camera watchdog.** A sleeping sensor is invisible to the
watchdog rather than something it keeps trying to recover: the watchdog already
ignores a camera that reports unavailable and only acts when consumers are
actively grabbing. On wake the frame-heartbeat is re-seeded, so a night-old
timestamp cannot read as a stall.
