# Waveshare ESP32-P4-86 performance audit

## Implementation and verification

The changes following this audit target the 720 × 720 Waveshare P4-86. The numbered findings below describe the original revision. See [updating an existing P4-86](../README.md#updating-an-existing-p4-86) for the application update and optional cache migration.

- **Rendering.** The P4-86 profile selects compiler performance optimisation, 15 ms touch reads, a 5 ms task sleep floor and the existing 30 ms display refresh period. Two 100-row RGB565 buffers allow drawing during a DMA transfer. The second buffer costs 144,000 bytes of PSRAM. Allocation failure falls back to one buffer. The last strip completes before the refresh returns. A missing DMA completion for one second triggers the ESP-IDF error handler to avoid recycling a buffer still owned by hardware.
- **Maps.** Each job captures its viewport under the UI lock. New gestures supersede old work at tile boundaries. An HTTP request already in progress can still delay the next viewport. The last completed full-screen map stays visible during replacement. Selecting a flight manually skips the five-second preview. Automatic cycling retains it.
- **Aircraft.** Polls target an eight-second start interval with missed slots skipped. Tracking tries the requested flight first. Wide traffic follows the current view, so newly exposed edges may populate on the next poll. Statistics and alerts stay scoped to the configured radius. A slow merge can show primary positions after 350 ms unless an airport filter is active or the selected aircraft is absent. This preview never emits an extra alert or observation.
- **Background work.** A single worker takes the latest pending traffic snapshot, checks the selected flight first, and publishes completed metadata. Airport-filtered matches can take another poll to appear. Log writes and remote notifications use separate bounded queues. The log queue applies backpressure when full. A saturated notification queue falls back to synchronous delivery. Pending items in RAM do not survive a power loss.
- **Storage.** The separately mounted tile area is optional. Existing OTA devices continue to use RAM and the original flash cache with the occupancy guard. A full asset bundle can be supplied to CMake. The build checks its size, so verify the source or hash separately.

Run `sh tools/host_tests.sh` to check geometry, clock parsing, provider selection, simulated slow replies, retry budgets and the type index. With the managed LVGL component installed, `make -C tools/simshot check` on Linux exercises three rapid zoom taps during a simulated render and renders the five main views. Use `OUT=/absolute/path/prefix` to retain the PPM files. The simulator uses synthetic traffic and offline HTTP.

For a board comparison, keep one view active for 100 redraws. The `lv_port` summary reports median, 95th percentile and maximum refresh duration, pixels, strip count, DMA wait per strip, longest touch read gap and longest UI lock hold. The view label follows the underlying panel or screensaver. The `flight_task` position log measures time to UI submission. Tile summaries report base-map cache hits, HTTP attempts and retries. Debug logging adds request bytes and elapsed time by slot, parse time, queue wait, enrichment duration and poll intervals. Slots 0–2 serve aircraft providers, 3 serves adsbdb and 4 serves hexdb. Compare the measurements with the same workload on the original firmware to estimate the speedup.

## Original audit

The best first changes are to stop repainting unchanged objects, preserve the last pan or zoom gesture, and give aircraft polling its own schedule. These address three different symptoms. Faster display transfers alone cannot fix a discarded gesture or a late aircraft update.

## Evidence and limits

I reviewed the P4-86 code at `072d171`, the local `build-p4-86` configuration and compiler commands, the bundled LVGL 8.4.0 source, the ESP-IDF 5.5.5 source used by that build, the local flash images and the saved boot log. The profile selects 720 × 720. The log shows a 360 MHz CPU, 32 MB PSRAM and a 140 KiB LVGL buffer. It ends around startup. There are no steady-state frame timings or HTTP traces in it. Priorities below reflect code paths and work counts. Actual savings need measurement on the board.

## Screen and touch

### 1. Stop telling LVGL to redraw objects that are already visible

The bundled `lv_obj_clear_flag()` invalidates the object whenever the requested mask includes `LV_OBJ_FLAG_HIDDEN`, even if the object is already visible. This undermines several existing optimisations.

- Radar clears that flag on the entire background image on every panel render. The detail card clears it before comparing its cached snapshot. List rows and logos are also shown repeatedly. A logo arriving can trigger both the list and the right panel to render again.
- With smooth motion enabled, every 100 ms the radar and ambient loops clear the flag on each visible aircraft, even if its pixel coordinates and angle stayed the same. LVGL stores 32 invalid rectangles. An additional rectangle outside those already covered can trigger a full-screen redraw. Measure how often this occurs on a busy map.
- Test a visibility helper that checks the current hidden flag before changing it. Keep explicit invalidation when a bitmap changes in place. Update only affected logo rows and use the existing change checks for text, images and styles. Reused logo descriptors need a content generation or an explicit refresh on replacement.

See `main/ui.c:852–865, 3591, 5866–5868, 5944–5946, 6251–6269, 6704–6758`. In `managed_components/lvgl__lvgl/src`, see `core/lv_obj.c:266–286`, `core/lv_refr.c:244–259`, `hal/lv_hal_disp.h:31–32` and `widgets/lv_img.c:70–74`.

### 2. Preserve gestures and show the latest requested map

On the full-screen map, pan and zoom update shared variables, but a busy worker rejects another submission. Once the worker has sampled the previous coordinates, a new gesture can go unrendered. Only opening or closing changes the generation used to reschedule. Radar zoom also returns early while busy. The radar job can even use an old bounding box with a newer zoom factor.

Keep one pending viewport per map. Snapshot its bounds, zoom and generation together under the UI lock, render outside it, discard stale results and immediately run the newest outstanding request. Keep the previous frame intact in a separate buffer until the new one is complete. Today the full-screen worker clears and writes the displayed buffer during a subsequent pan, then deletes and recreates all overlay children. Keep controls alive and update the bitmap and marker positions instead.

The embedded route view also deliberately holds a world preview for **five seconds** even when tiles are ready. Reveal them immediately on manual selection and keep the overview as an option for automatic cycling.

See `main/ui_map.c:231–278, 470–551`, `main/tilemap.c:881–885` and `main/ui.c:184, 1549–1556, 1894–1935, 1982–1996, 2033–2050`.

### 3. Shorten work done while touch processing is blocked

The LVGL task reads touch and draws under the same mutex. Other tasks call `ui_update()` while owning it. Most HTTP work is already outside this lock. Several expensive local operations remain.

- The full-screen map frees the decoded world image on close, then reopens and decodes the PNG in the next open callback. Keep it resident on this P4 when memory permits. Flags also use synchronous flash reads on cache misses and store raw PNGs. Predecode them as the logo worker does and remember missing files.
- A new map can look up 16 airport tags. Each local hit scans an index of up to thousands of entries and opens and seeks the TSV file. Use the IATA field already in the index for tags, skip the work when tags are disabled, and cache full records for detail cards.
- For qualifying descending aircraft the detail card computes a great-circle distance to every runway. Filter by a conservative geographic bounding box before doing trigonometry and calculate the result outside LVGL.
- Retro mode updates ten beam lines and the opacity of each valid blip and label every 40 ms. Skip hidden labels and unchanged opacity levels. If still expensive, draw the sweep as one custom object and invalidate only the swept region.

See `main/lvgl_port.c:534–536`, `main/ui_map.c:81–132, 314, 587`, `main/flags.c:34–104`, `main/ui.c:2373–2415, 3613–3625, 5100–5136, 6449–6463`, `main/airports.c:28–36, 148–157, 270–282` and `main/runways.c:125–158`.

### 4. Measure DMA wait before redesigning the display port

The P4-86 already uses native orientation, RGB565 and DMA2D. LVGL has one 720 × 100 PSRAM draw buffer and waits for each transfer to finish. A full screen is 1,036,800 bytes and takes eight sequential strips. The semaphore releases the CPU while waiting, but LVGL cannot draw the next strip or process touch during that wait.

If the wait is substantial, try two partial draw buffers with one transfer in flight. Two 50-row buffers use the same memory as today but double the full-screen strip count. Two 100-row buffers cost an extra 144,000 bytes. Signal completion through the existing semaphore and an LVGL wait callback, or a verified completion path. Release a buffer only after DMA finishes and handle failures without hanging LVGL. This is separate from adding panel framebuffers for tearing.

The build uses `-Og` for both the application and LVGL. Compare an isolated build using `CONFIG_COMPILER_OPTIMIZATION_PERF=y` (`-O2`). Check the resulting image fits the 0x280000-byte OTA slot. The local binary has about 207 KiB of headroom. Touch sampling and refresh are both configured for 30 ms with a 10 ms task sleep floor. Once stalls are addressed, compare 15 ms touch sampling and a 5 ms sleep floor before increasing redraw frequency.

See `main/lvgl_port.c:368–378, 413–433, 534–544`, `main/p4_86_lcd_port.c:62–74, 102–115`, `build-p4-86/sdkconfig:799–807, 850–852, 2935–2936` and `partitions.csv`.

## Aircraft and map networking

### 1. Give positions a predictable schedule

The configured eight seconds is a sleep **after** the cycle. The task can perform eight route lookups, seven 250 ms pacing sleeps, airline and time-zone lookups, logging, notifications, weather and update checks before sleeping. The pacing alone can add 1.75 seconds. Early rendering sometimes shows positions before enrichment, but the next poll still waits. With warm route caches even the first render of that cycle can wait for other work.

Schedule from poll start using a monotonic clock, skip missed periods without catch-up bursts, and publish fresh positions before nonessential work. Move enrichment to a bounded queue prioritising the selected flight and visible rows. Preserve rate limits, billing controls and alert deduplication. Give each HTTP client one owner and publish completed cache entries as snapshots. The current route and airline paths share keep-alive slot 3. Simply running them in parallel would introduce races.

At startup, defer reverse geocoding and time-zone lookup until after the first aircraft request once coordinates are known. In single-flight mode, query the tracked flight first and fetch the nearby list only when needed as fallback.

See `main/flight_task.c:763–787, 874–910, 985–1031, 1094–1125, 1165–1229`, `main/routes.c:269–289, 395, 452–535`, `main/airlines.c:87` and `main/notify.c:29–42`.

### 2. Avoid redundant downloads and bound slow sources

- After the first success the normal Internet path asks other eligible providers serially before returning. When the primary already supplies 80 aircraft, the merge loop cannot add even one. Skip that second request when full, including for local receivers with merging enabled. Preserve fallback on primary failure.
- A failed primary can be tried again as an extra source after a fallback succeeds. Track providers attempted during the cycle. The five-second merge budget is checked only before starting a request. A reused client retains its original timeout, so switching between the 12-second primary role and four-second secondary role can use the wrong timeout. Reapply `esp_http_client_set_timeout_ms()` on reuse and account for time already spent before allowing a retry. Socket timeouts alone do not guarantee an end-to-end deadline.
- **Traffic on the whole map** defaults to on. The default 54 NM radius becomes 117 NM, about 4.7 times the geographic area, even in detail view. Actual bytes depend on traffic. Responses are buffered up to 256 KiB and fully parsed before keeping the nearest 80. Compare the setting off first. Longer term, derive the necessary coverage from the active viewport, retain a margin for switching views, and index the aircraft type table instead of scanning it for every candidate.

See `main/flight_data.c:20, 142–144, 245–315, 339–355, 425–476, 544–558`, `main/http_util.c:223–226, 248–310`, `main/flight_task.c:857–882`, `main/settings.c:126` and `main/types.c:55–86`.

### 3. Make map caching work with the installed assets

The saved boot log reports **8,454 / 10,228 KiB used (82.7%)**. At that occupancy the 75% guard disables new persistent tile writes. Existing flash tiles can still be read and the P4 has a 4 MiB compressed RAM cache. Uncached areas may require fresh downloads after a reboot. Keep the guard. Consider a leaner logo bundle or a dedicated tile partition in the unused upper half of the 32 MB flash on a planned factory build. A partition change needs a migration plan.

The local factory image's asset region matches `upstream-assets.bin` by SHA-256. The separate `assets.bin` referenced by `flash_args` lacks the airport TSV, logo and flag PNGs, and world map present in that factory image. A full local flash would change the workload and could increase online lookups. Keep the same assets when comparing application builds.

One FIFO worker handles interactive tiles, ambient prewarming, airport metadata and weather. Prioritise visible requests and yield between tiles when a newer viewport is pending. Avoid borrowing and invalidating the prewarmed ambient canvas for every radar or route render if a dedicated P4 scratch buffer fits. Reuse a complete ambient frame on re-entry until stale.

See `build-p4-86/boot-serial.log:49, 90–94`, `main/tilemap.c:36–60, 74–76, 253–268, 930–964`, `main/ui.c:1436–1444, 1506, 1904, 2411, 2523, 4779` and `partitions.csv`.

## Board verification

1. Record an unchanged baseline and repeat the same sequence after each change. Keep the asset partition, location, traffic settings and web panel usage consistent. Compare a cold boot with a warm map separately.
2. Aggregate LVGL refresh time and pixels through `monitor_cb`, plus flush count, DMA wait, longest gap between touch reads and UI lock hold time. Report median and 95th percentile per view. Avoid logging every frame.
3. Time poll start to start, response bytes and duration by provider, parse time, first visible positions, enrichment, tile queue wait, cache hits and retries. Log provider names without URLs, keys or coordinates.
4. Scroll the list, switch aircraft, reopen the same map, and tap zoom three times during an outstanding tile request. Confirm the final viewport reflects all three taps without a fourth. Compare radar with smooth motion off and on, then retro with busy traffic. Check for stale images, tearing and memory loss after repeated switches.
5. Simulate a slow optional provider against a test fixture. Verify that fresh primary positions remain timely, the secondary is skipped when the list is full, and timeouts do not cause a burst of retries.
