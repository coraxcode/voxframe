# Voxframe Quick Tutorial

`voxframe` is a small Linux program for **PNG/GIF avatar overlays**.

It shows an image on screen, and when you speak into the microphone, it changes image.

It works best on **X11 + i3wm + picom**.

## 1. Compile

```bash
gcc -O2 -Wall -Wextra -pedantic -std=c11 voxframe.c -o voxframe \
    -lX11 -lXext -lpng -lgif -lpulse-simple -lpulse -lncurses -lm -lpthread
```

## 2. Run Picom

Without a compositor, transparent windows often appear with a black background.

Start picom:

```bash
picom --backend xrender -b
```

To start picom automatically in i3, add this to:

`~/.config/i3/config`

```bash
exec_always --no-startup-id picom --backend xrender
```

Reload i3:

```bash
i3-msg reload
i3-msg restart
```

## 3. Simplest Use

```bash
./voxframe -i idle.png talk.png -s 500
```

What it does:
- `idle.png` = image shown when silent
- `talk.png` = image shown when speaking
- `-s 500` = overlay size 500 px

## 4. Main Functions

### `-i`
Main images for bank 1.

Accepts **1 to 3 files**:

- first = idle
- second = talk
- third = optional random talk variant

Examples:

```bash
./voxframe -i idle.png talk.png
```

```bash
./voxframe -i idle.png talk.png talk2.png
```

With 3 files, while speaking, `voxframe` may randomly use the third image too.

It accepts **PNG and GIF**.

Example with GIF:

```bash
./voxframe -i idle.png talk.gif
```

### `-I`
Shout images.

Used when the microphone detects a much louder voice.

Accepts **1 or 2 files**.

Examples:

```bash
./voxframe -i idle.png talk.png -I shout.png
```

```bash
./voxframe -i idle.png talk.png -I shout1.gif shout2.png
```

### `-b`
Second image bank.

Accepts **1 or 2 files**:

- first = bank 2 idle
- second = bank 2 talk

Example:

```bash
./voxframe -i idle.png talk.png -b idle2.png talk2.png
```

Switch bank with:
- `1` or `F1` = bank 1
- `2` or `F2` = bank 2

### `-s`
Overlay size in pixels.

Examples:

```bash
./voxframe -i idle.png talk.png -s 300
```

```bash
./voxframe -i idle.png talk.png -s 500px
```

The image is centered and shrunk evenly. It does **not stretch**.

### `-m`
Microphone picker.

It lists available microphones, lets you choose one, then starts normally.

Example:

```bash
./voxframe -m -i idle.png talk.png
```

### `-d`
Choose microphone directly by source name.

Example:

```bash
./voxframe -d alsa_input.pci-0000_00_1f.3.analog-stereo -i idle.png talk.png
```

### `-t`
Microphone sensitivity.

Lower value = reacts more easily.  
Higher value = needs louder sound.

Example:

```bash
./voxframe -i idle.png talk.png -t 0.015
```

### `-v`
Return speed to idle image.

Range:
- `0` = instant
- `10` = slowest

Examples:

```bash
./voxframe -i idle.png talk.png -v 0
```

```bash
./voxframe -i idle.png talk.png -v 8
```

## 5. Moving the Overlay

Hold **Ctrl** and drag the **upper-left corner** of the overlay.

That lets you place it anywhere on screen.

## 6. Example Commands

Simple PNG:

```bash
./voxframe -i idle.png talk.png -s 500
```

PNG + animated GIF:

```bash
./voxframe -i idle.png talk.gif -s 500
```

With shout image:

```bash
./voxframe -i idle.png talk.png -I shout.png -s 500
```

With random talking variant:

```bash
./voxframe -i idle.png talk.png talk2.png -s 500
```

With second bank:

```bash
./voxframe -i idle.png talk.png -b idle2.png talk2.png -s 500
```

Choose microphone interactively:

```bash
./voxframe -m -i idle.png talk.png -s 500
```

Fast return to idle:

```bash
./voxframe -i idle.png talk.png -v 0 -s 500
```

## 7. Recommended Way to Use with i3 + Picom

First start picom:

```bash
picom --backend xrender -b
```

Then run voxframe:

```bash
./voxframe -m -i idle.png talk.png -s 500 -v 1
```

That is the safest simple setup.

## 8. If Transparency Is Black

Do this:

```bash
pkill picom
picom --backend xrender -b
./voxframe -i idle.png talk.png -s 500
```

If transparency still looks wrong, the issue is usually:
- picom not running
- X11 compositor problem
- rendering issue in the program build

## 9. Quick Summary

- `-i` = main images
- `-I` = shout images
- `-b` = second bank
- `-s` = size
- `-m` = list/select mic
- `-d` = choose mic directly
- `-t` = mic sensitivity
- `-v` = speed to return to idle
