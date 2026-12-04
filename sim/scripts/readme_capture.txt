# moss-orb-badge README Screenshots & Animation Frames Script
# Run with: ./sim/build/orb_sim --fake --script sim/scripts/readme_capture.txt --out <dir>

wait 64

# === 1. Static: Home (MOSS) ===
assert_app home
assert_state awake focus:moss non_black
shot static_home.png

# === 2. GIF 1: Home Carousel Swipe (MOSS -> Frame -> Hourglass -> Snake -> Meeting -> Settings -> MOSS) ===
shot gif_home_00.png
wait 80
shot gif_home_01.png

# Swipe 0 -> 1
down 360 233
wait 16
drag_to 290 233 64
shot gif_home_02.png
drag_to 200 233 64
shot gif_home_03.png
drag_to 110 233 64
shot gif_home_04.png
up
wait 80
shot gif_home_05.png
wait 80
shot gif_home_06.png
wait 200
shot gif_home_07.png
wait 200

# Swipe 1 -> 2
down 360 233
wait 16
drag_to 270 233 64
shot gif_home_08.png
drag_to 150 233 64
shot gif_home_09.png
up
wait 80
shot gif_home_10.png
wait 80
shot gif_home_11.png
wait 200
shot gif_home_12.png
wait 200

# Swipe 2 -> 3
down 360 233
wait 16
drag_to 270 233 64
shot gif_home_13.png
drag_to 150 233 64
shot gif_home_14.png
up
wait 80
shot gif_home_15.png
wait 80
shot gif_home_16.png
wait 200
shot gif_home_17.png
wait 200

# Swipe 3 -> 4
down 360 233
wait 16
drag_to 270 233 64
shot gif_home_18.png
drag_to 150 233 64
shot gif_home_19.png
up
wait 80
shot gif_home_20.png
wait 80
shot gif_home_21.png
wait 200
shot gif_home_22.png
wait 200

# Swipe 4 -> 5 (Meeting -> Settings)
down 360 233
wait 16
drag_to 270 233 64
shot gif_home_23.png
drag_to 150 233 64
shot gif_home_24.png
up
wait 80
shot gif_home_25.png
wait 80
shot gif_home_26.png
wait 200
shot gif_home_27.png
wait 200
assert_state focus:settings

# Swipe 5 -> 0 (wrap back to MOSS)
down 360 233
wait 16
drag_to 270 233 64
shot gif_home_28.png
drag_to 150 233 64
shot gif_home_29.png
up
wait 80
shot gif_home_30.png
wait 80
shot gif_home_31.png
wait 200
shot gif_home_32.png
assert_state focus:moss

# === 3. GIF 2: MOSS Emotion Switch + Static MOSS Happy ===
tap 233 233 64
wait 420
assert_app moss
assert_state awake non_black
shot gif_moss_00.png
wait 160
shot gif_moss_01.png

# neutral -> happy
key B
wait 80
shot gif_moss_02.png
wait 80
shot gif_moss_03.png
wait 80
shot gif_moss_04.png
wait 160
shot gif_moss_05.png
shot static_moss.png
wait 240
shot gif_moss_06.png

# happy -> sad
key B
wait 80
shot gif_moss_07.png
wait 80
shot gif_moss_08.png
wait 80
shot gif_moss_09.png
wait 240
shot gif_moss_10.png

# sad -> angry
key B
wait 80
shot gif_moss_11.png
wait 80
shot gif_moss_12.png
wait 80
shot gif_moss_13.png
wait 240
shot gif_moss_14.png

# angry -> surprised
key B
wait 80
shot gif_moss_15.png
wait 80
shot gif_moss_16.png
wait 80
shot gif_moss_17.png
wait 240
shot gif_moss_18.png

# surprised -> thinking -> sleepy -> love
key B
wait 360
key B
wait 360
key B
wait 80
shot gif_moss_19.png
wait 80
shot gif_moss_20.png
wait 80
shot gif_moss_21.png
wait 240
shot gif_moss_22.png
wait 240
shot gif_moss_23.png

# love -> neutral (loop back)
key B
wait 80
shot gif_moss_24.png
wait 80
shot gif_moss_25.png
wait 160
shot gif_moss_26.png

# Return Home
key H
wait 460
assert_app home
assert_state focus:moss

# === 4. GIF 3: Electronic Frame Motion + Static Frame ===
down 360 233
drag_to 120 233 140
up
wait 460
assert_state focus:frame
tap 233 233 64
wait 420
assert_app frame
assert_state awake non_black

# Capture 24 frames at 80ms interval with subtle tilt for holo sheen & parallax
shot gif_frame_00.png
wait 80
shot gif_frame_01.png
wait 80
tilt 0.25 -0.10
shot gif_frame_02.png
wait 80
shot gif_frame_03.png
wait 80
tilt 0.50 -0.20
shot gif_frame_04.png
wait 80
shot gif_frame_05.png
wait 80
tilt 0.70 -0.35
shot gif_frame_06.png
wait 80
shot gif_frame_07.png
wait 80
shot gif_frame_08.png
shot static_frame.png
wait 80
shot gif_frame_09.png
wait 80
tilt 0.45 -0.25
shot gif_frame_10.png
wait 80
shot gif_frame_11.png
wait 80
tilt 0.15 -0.10
shot gif_frame_12.png
wait 80
shot gif_frame_13.png
wait 80
tilt -0.20 0.10
shot gif_frame_14.png
wait 80
shot gif_frame_15.png
wait 80
tilt -0.45 0.20
shot gif_frame_16.png
wait 80
shot gif_frame_17.png
wait 80
tilt -0.20 0.10
shot gif_frame_18.png
wait 80
shot gif_frame_19.png
wait 80
tilt 0.0 0.0
shot gif_frame_20.png
wait 80
shot gif_frame_21.png
wait 80
shot gif_frame_22.png
wait 80
shot gif_frame_23.png

# Return Home
key H
wait 460
assert_app home
assert_state focus:frame

# === 5. Static: Hourglass Flowing ===
down 360 233
drag_to 120 233 140
up
wait 460
assert_state focus:hourglass
tap 233 233 64
wait 460
assert_app hourglass
assert_state awake
# Set 1 min via rim crown dial
down 415 233
drag_to 364 102 120
drag_to 233 48 120
drag_to 102 102 120
drag_to 48 233 120
drag_to 102 364 120
drag_to 233 418 120
drag_to 364 364 120
drag_to 415 233 120
drag_to 392 142 120
up
wait 160
# Tap to start countdown without triggering face-down screen sleep
tap 233 233 64
wait 12000
assert_app hourglass
assert_state awake non_black
shot static_hourglass.png
key H
wait 460
assert_app home
assert_state focus:hourglass

# === 6. Static: Snake Playing ===
down 360 233
drag_to 120 233 140
up
wait 460
assert_state focus:snake
tap 233 233 64
wait 460
assert_app snake
assert_state awake
tap 233 233 64
tilt -0.85 -0.45
wait 1550
tilt 0.70 -0.55
wait 750
assert_app snake
assert_state awake non_black
shot static_snake.png
tilt 0.0 0.0
key H
wait 460
assert_app home
assert_state focus:snake

# === 7. Static: Meeting Recording & Summary ===
down 360 233
drag_to 120 233 140
up
wait 460
assert_state focus:meeting
tap 233 233 64
wait 460
assert_app meeting
assert_state awake
tap 233 178 64
wait 21050
assert_app meeting
assert_state awake non_black
shot static_meeting_recording.png
down 233 402
wait 1060
up
wait 2800
assert_app meeting
assert_state awake non_black
shot static_meeting_summary.png
key H
wait 460
assert_app home
assert_state focus:meeting

# === 8. Static: Settings (6th App) ===
net_mock connected OrbStudio-5G 192.168.1.42
set_key sk-moss-demo-key-9f2a
power_set 60 80
down 360 233
drag_to 120 233 140
up
wait 460
assert_state focus:settings
tap 233 233 64
wait 460
assert_app settings
assert_state awake settings:list non_black
shot static_settings.png
