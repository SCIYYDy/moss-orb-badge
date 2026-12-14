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

# === 3. GIF 2: MOSS Live Conversation (Listening + Thinking + Happy/Surprised/Sad + Subtitles) ===
tap 233 233 64
wait 420
assert_app moss
assert_state awake non_black

# Tap face to start fake live conversation
tap 233 210 64
wait 750

# Step 1: Listening (user ASR subtitle + pulsing cyan mic ring)
shot gif_moss_00.png
wait 180
shot gif_moss_01.png
wait 180
shot gif_moss_02.png
wait 180
shot gif_moss_03.png
wait 180
shot gif_moss_04.png
wait 180
shot gif_moss_05.png
wait 180
shot gif_moss_06.png
wait 180
shot gif_moss_07.png
wait 180

# Step 2: Thinking (animated ? + spinning rim arc)
shot gif_moss_08.png
wait 200
shot gif_moss_09.png
wait 200
shot gif_moss_10.png
wait 200
shot gif_moss_11.png
wait 200
shot gif_moss_12.png
wait 200
shot gif_moss_13.png
wait 200

# Step 3: Speaking Happy (smiling eyes + live scrolling bot subtitle + pink halo)
shot gif_moss_14.png
wait 190
shot gif_moss_15.png
wait 190
shot gif_moss_16.png
wait 190
shot gif_moss_17.png
wait 190
shot gif_moss_18.png
wait 190
shot gif_moss_19.png
wait 190
shot gif_moss_20.png
wait 190
shot gif_moss_21.png
wait 190
shot gif_moss_22.png
wait 190
shot gif_moss_23.png
shot static_moss.png
wait 190
shot gif_moss_24.png
wait 190
shot gif_moss_25.png
wait 190

# Advance into Step 5: Speaking Surprised (wide eyes + scrolling story subtitle)
wait 2900
shot gif_moss_26.png
wait 220
shot gif_moss_27.png
wait 220
shot gif_moss_28.png
wait 220
shot gif_moss_29.png
wait 220
shot gif_moss_30.png
wait 220
shot gif_moss_31.png
wait 220

# Barge-in tap -> Step 6 -> Step 7: Empathy Sad (deep blue halo + teardrop + comforting reply)
tap 233 210 64
wait 1800
shot gif_moss_32.png
wait 220
shot gif_moss_33.png
wait 220
shot gif_moss_34.png
wait 220
shot gif_moss_35.png
wait 220
shot gif_moss_36.png
wait 220
shot gif_moss_37.png
wait 180

# Return Home
key H
wait 460
assert_app home
assert_state focus:moss

# === 4. GIF 3: Electronic Frame Pure-Pixel Dual-Phase Ribbon Flow ===
down 360 233
drag_to 120 233 140
up
wait 460
assert_state focus:frame
tap 233 233 64
wait 420
assert_app frame
assert_state awake non_black

# Clean full-bleed artwork before drawing
shot gif_frame_00.png
wait 120
# Open circular 3-button HUD (linger 2 frames for readability)
tap 233 233 64
wait 96
shot gif_frame_01.png
wait 120
shot gif_frame_02.png
# Enter Draw Ribbon mode & safely clear any preexisting persisted strokes
tap 233 290 64
wait 96
down 171 388
wait 650
up
wait 64
shot gif_frame_03.png
# Stroke 1: upper sunset clouds (left -> right)
down 82 158
wait 32
drag_to 180 144 80
shot gif_frame_04.png
drag_to 290 148 80
shot gif_frame_05.png
drag_to 382 162 80
up
wait 48
shot gif_frame_06.png
# Stroke 2: twilight lake shimmering ripples (left -> right)
down 82 332
wait 32
drag_to 190 342 80
shot gif_frame_07.png
drag_to 300 336 80
shot gif_frame_08.png
drag_to 384 328 80
up
wait 96
shot gif_frame_09.png
wait 160
shot gif_frame_10.png
wait 160
shot gif_frame_11.png
# Tap Done -> HUD gone, live pure-pixel dual-phase flow (26 frames)
tap 295 388 64
wait 96
shot gif_frame_12.png
shot static_frame.png
wait 110
shot gif_frame_13.png
wait 110
shot gif_frame_14.png
wait 110
shot gif_frame_15.png
wait 110
shot gif_frame_16.png
wait 110
shot gif_frame_17.png
wait 110
shot gif_frame_18.png
wait 110
shot gif_frame_19.png
wait 110
shot gif_frame_20.png
wait 110
shot gif_frame_21.png
wait 110
shot gif_frame_22.png
wait 110
shot gif_frame_23.png
wait 110
shot gif_frame_24.png
wait 110
shot gif_frame_25.png
wait 110
shot gif_frame_26.png
wait 110
shot gif_frame_27.png
wait 110
shot gif_frame_28.png
wait 110
shot gif_frame_29.png
wait 110
shot gif_frame_30.png
wait 110
shot gif_frame_31.png
wait 110
shot gif_frame_32.png
wait 110
shot gif_frame_33.png
wait 110
shot gif_frame_34.png
wait 110
shot gif_frame_35.png
wait 110
shot gif_frame_36.png
wait 110
shot gif_frame_37.png
wait 110

# Return Home
key H
wait 460
assert_app home
assert_state focus:frame

# === 5. GIF 4: Gravity Physics Hourglass + Static Hourglass ===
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
wait 11000
assert_app hourglass
assert_state awake non_black
# Capture 36 frames of tilting gravity sand flow (level -> tilt right -> tilt left -> level)
shot gif_hourglass_00.png
wait 120
shot gif_hourglass_01.png
wait 120
shot gif_hourglass_02.png
wait 120
shot gif_hourglass_03.png
wait 120
tilt 0.55 0.10
shot gif_hourglass_04.png
wait 120
shot gif_hourglass_05.png
wait 120
shot gif_hourglass_06.png
wait 120
shot gif_hourglass_07.png
wait 120
tilt 0.90 0.15
shot gif_hourglass_08.png
wait 120
shot gif_hourglass_09.png
wait 120
shot gif_hourglass_10.png
wait 120
shot gif_hourglass_11.png
wait 120
shot gif_hourglass_12.png
shot static_hourglass.png
wait 120
shot gif_hourglass_13.png
wait 120
shot gif_hourglass_14.png
wait 120
shot gif_hourglass_15.png
wait 120
tilt 0.25 0.05
shot gif_hourglass_16.png
wait 120
shot gif_hourglass_17.png
wait 120
shot gif_hourglass_18.png
wait 120
shot gif_hourglass_19.png
wait 120
tilt -0.60 0.10
shot gif_hourglass_20.png
wait 120
shot gif_hourglass_21.png
wait 120
shot gif_hourglass_22.png
wait 120
shot gif_hourglass_23.png
wait 120
tilt -0.90 0.15
shot gif_hourglass_24.png
wait 120
shot gif_hourglass_25.png
wait 120
shot gif_hourglass_26.png
wait 120
shot gif_hourglass_27.png
wait 120
shot gif_hourglass_28.png
wait 120
shot gif_hourglass_29.png
wait 120
shot gif_hourglass_30.png
wait 120
tilt -0.25 0.05
shot gif_hourglass_31.png
wait 120
shot gif_hourglass_32.png
wait 120
shot gif_hourglass_33.png
wait 120
tilt 0.0 0.0
shot gif_hourglass_34.png
wait 120
shot gif_hourglass_35.png
wait 120
key H
wait 460
assert_app home
assert_state focus:hourglass

# === 6. GIF 5: Circular 360-deg Nokia Monochrome Pixel Snake (Eat #1 -> Antipodal Portal Wrap -> Eat #2) ===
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
wait 200
assert_app snake
assert_state awake non_black
shot gif_snake_00.png
wait 100
shot gif_snake_01.png
wait 100
shot gif_snake_02.png
wait 100
shot gif_snake_03.png
wait 100
shot gif_snake_04.png
wait 100
shot gif_snake_05.png
wait 100
shot gif_snake_06.png
wait 100
shot gif_snake_07.png
wait 100
shot gif_snake_08.png
wait 100
shot gif_snake_09.png
wait 100
shot gif_snake_10.png
wait 100
shot gif_snake_11.png
wait 100
shot gif_snake_12.png
wait 100
shot gif_snake_13.png
wait 100
shot gif_snake_14.png
wait 100
shot gif_snake_15.png
wait 100
shot gif_snake_16.png
wait 100
shot gif_snake_17.png
wait 100
shot gif_snake_18.png
wait 100
shot gif_snake_19.png
wait 100
shot gif_snake_20.png
wait 100
shot gif_snake_21.png
wait 100
shot gif_snake_22.png
wait 100
shot gif_snake_23.png
wait 100
tilt -0.85 0.10
shot gif_snake_24.png
wait 100
shot gif_snake_25.png
wait 100
shot gif_snake_26.png
shot static_snake.png
wait 100
shot gif_snake_27.png
wait 100
shot gif_snake_28.png
wait 100
shot gif_snake_29.png
wait 100
shot gif_snake_30.png
wait 100
shot gif_snake_31.png
wait 100
shot gif_snake_32.png
wait 100
shot gif_snake_33.png
wait 100
shot gif_snake_34.png
wait 100
shot gif_snake_35.png
wait 100
tilt -0.85 -0.20
shot gif_snake_36.png
wait 100
shot gif_snake_37.png
wait 100
shot gif_snake_38.png
wait 100
shot gif_snake_39.png
wait 100
shot gif_snake_40.png
wait 100
shot gif_snake_41.png
wait 100
shot gif_snake_42.png
wait 100
shot gif_snake_43.png
wait 100
shot gif_snake_44.png
wait 100
shot gif_snake_45.png
wait 100
shot gif_snake_46.png
wait 100
shot gif_snake_47.png
wait 100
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
