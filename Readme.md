# Polaris-3DS
![Logo](res/logonah.jpg)

![Screenshot](res/Combined.bmp)

<p align="center"> 
  <a href="https://github.com/Anxietytimmy/Polaris-3DS/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/Anxietytimmy/Polaris-3DS?style=flat-square&color=8fa3b3"></a>
  <img alt="New 3DS and 3DS" src="https://img.shields.io/badge/platform-New%203DS%20%7C%203DS-c4453a?style=flat-square">
  <a href="https://ko-fi.com/chrononsyndrome"><img alt="Support on Ko-fi" src="https://img.shields.io/badge/Ko--fi-FF5E5B?logo=kofi&logoColor=white&style=flat-square"></a>
</p>

- A 3/2DS camera app with nice features

## Feautures
- Take 640x480 images with all 3 cameras
- Display the camera output and view images at 800px (not avalible on 2DS)
- Control various settings such as exposure bias, noise filtering, and white balance
- Stack camera frames for enhanced quality and noise reduction in low light conditions
- Take 3D images using the outer cameras (N2DSXL and 2DS unavalible)
- Use data from both outer cameras to extend the field of view in Dual mode.
- Take pictures from both an outer and the inner camera simultaniously.
- Save images as JPG, PNG or RAW (.DNG).
- Save GIFs from frames dumped into memory.
- (EXPERIMENTAL) Save 60FPS Gifs.
- Apply various effects to images, simple ones like color filters to denoising and dithering effects
- Cache images into memory, or save a sequence of images into it.
- Choice between Extended memory (80MB/178MB) or normal memory allocation (64/124) in downloads.
- Use the IR LED on N3DS Models for surpringly good night vision.

## Controls
- R takes a picture
- L takes a GIF/Saves frames to memory
- A forces an alignment of the current view
- Y switches the current camera.
- X switches the horizontal resolution.
- Start = break;
- Dpad/Circle pad moves around the UI
- Touch is supported
- A gallery, photo and gif buttons are displayed, controlling their respective functions

## Modes
### Single Camera
- Use one of the 3 cameras to take images with manual control.
- Low light stacking is avalible.

### Dual
- Only avalible when using the outer cameras, extends FOV
- This mode uses the calibration data from the 3DS as well as a manual calibration
- This manual calibration is always triggered by taking an image, although it can be triggered with a button press
- The calibration will take into account the physical characteristics such as seperation of each lens 
- It will also analyize the current camera data to automatically align itself depending on the distance to the subject
- The closer the subject the larger the FOV extension is
- Different 3DS models will have varrying effects
- When using low light stacking in this mode, its effect is greatly enhanced

### Alignment Test
- Only avalible when using the outer cameras
- This mode is useful for troubleshooting alignment issues in Dual or 3D mode
- It shows both camera feeds overlayed for manual per pixel calibration if desired
- This mode also saves seperate files for each camera

### 3D mode
- Only avalible when using outer cameras
- Not avalible on 2DS/N2DSXL
- 800px is unavalible in this mode as 3D must activate the paralax barrier, halving the horizontal resolution
- This mode functions similarly to Dual, however it also saves 3D images which can be viewed in 3D as well
- Low light stacking is disabled in this mode
- FOV is reduced 

### Front + Back
- Uses the front and Outer2 (usually left) camera at the same time.
- The view can be configured to either the outer camera as a background with the front camera as an insert.
- Saving with the side by side view will save both images as one large image.
- Insert will instead save them seperately.
- Low light stacking is disabled in this mode. 

### HFR (Experimental)
- Only avalible using the outer cameras.
- Normally on 3DS, when two cameras are active they are "vsynced" together. 
- However, there is nothing stopping you from giving them an offset.
- This mode deliberately offsets the camera by 16.6~ms.
- While this results in an odd viewfinder, we can use it to save pseudo 60fps content.
- However, saving this quickly becomes an issue for performance.
- N3DS can generally keep up around 512x384-400x240, while O3DS needs 320x240 to keep up
- Auto exposure, Noise filtering, and manual exposure are all either disabled or set to their lowest value
- Otherwise, the cameras will miss the 16.6ms deadline.
- When taking a capture, the cameras will recalibrate before recording begins for about a second to ensure capture timings can be as short as possible.

## Camera settings
### Camera
- Choses which camera is currently active. 
- Outer 1 + 2 is shown when Dual/3D is active, and Inner + Outer 2 when Front + Back.

### Resolution/Frame rate
- Controls the resolution at which cameras are sampled, as well as maximum exposure time
- 640x480-160x120 are supported. 
- Frame rate sets the maximum exposure time, lower values will allow for more light to reach the sensor
- This results in less noise or more light in a scene.

### Top screen
- Controls the display mode. 
- Every 3DS model except the 2DS has an unused 800x240 mode for the top screen.
- Presumably this was for previewing 3D during development
- The 2DS cannot use this due to lacking the pixels, as it is simply one large screen split in half.
- 800px will double the horizontal resolution. allowing for sharper and clearer previews and image viewing for an almost nonexistant performance penalty.
- 3D will force 400px as the paralax barrier despite using 800 lines, splits into 400 per eye.

### Front + Back view
- Chooses how Front + Back displays the camera and saves the image
- Insert has the outer camera as much larger than the inner.
- The inner is then shown in a small window on the lower right frame.
- Side by side shows them as the name implies.
- Choosing side by side will also stitch together the cameras when saving them.

### IR LED
- Only avalible on N3DS/N3DSXL
- Face tracking on N3DS is facilitated in low light conditions by an Infrared LED on the side of the front camera.
- This also results in the front camera on these models being extremely sensitive to infrared light
- Not only does this result in some very intersting captures outdoors, but it also meanas that a surpringly good night vision experience.

## Image settings
### Auto Exposure/Exposure
- Controls weather the 3DS will automatically adjust exposure and ISO or if it should be disabled
- As of right now, I haven't found a way to manually set exposure/ISO values, so this is as close as it gets
- When using auto exposure, the exposure setting acts as a bias, while without it, it can sometimes influence the final image
- However most of the time it seems to just do nothing at all except when set to a positive value
- In HFR mode, it is enabled for one second before locking, with Manual set to -5.

### White Balance
 - Allows the user to have WB be automatically set or manually set to a desired value

### Noise Filter
- Toggles the camera's default Noise Filter on or off
- Off can reduce the time taken when writing images and is recommend to be off for stacking
- Forced off for HFR.

### Gif Size
- Save GIFS as full size or half size
- Relative to the saved resolution
- Can increase live gif performance

### Clear after save
- Controls how the user is prompted after saving a series of frames.
- Ask prompts the user, Always will clear, and never is self explainitory.

### HFR Align
- Controls if Gifs are aligned in post, similar to auto align when using HFR.
- If this is not enabled, then the image will shift perspectives constantly, especially the closer an object is.

## Photo settings
### Low Light
- Controls the amount of frames stacked for low light conditons
- At 16frames, there is an option to instead stack images for denoising only
- Dependiong on the mode, it will also use both cameras to increase its effect.

### Photo format
- Sets JPG or PNG as the format of choice for saved images

### Save RAW
- Toggle saving a .DNG file
- The 3DS camera doesn't actually support sending raw camera data, so what is written is the RGB565 data recieved.
- .DNG files are saved alongside the chosen format
- Not used in RAM as files saved there are already RAW

### Save to
- Sets save location, either the SD card or RAM
- RAM has 4-8MB for saving images, only really inteded for testing.

### Shutter sound
- Sets if the shutter sound is active or not

### Clear RAM
- Pressing this resets all images stored in RAM, useful after frames have been written.

### Live GIF
- Enabling this will record GIF data as it is being saved to memory
- The recording will end when either memory is exhausted or 16384 frames are reached in total
- Disabling will instad save frames directly into memory before following the usual prompts

## Post Process filter settings
### Color
- Simple color filter
- Options are B/W, Sepia, Warm, Cool, Cyanotype, and Puke Geen

### Denoise/Sharpen
- Post process denoising/sharpening step, with low, medium and high settings.

### Contrast/Saturation
- Post process Saturation/Contrast adjustment setting, from -3 to +3.

### Dither
- Simple dithering effect, between 1/2 bit dithering with or without bayer.

### Remember settings
- When enabled, this will read and write to a configuration file (settings.ini), all current settings
- It will be saved on exit, at which point the settings will be restored once the app is opened again

## Dual/3D settings
### Distance
- Sets the distance value used for automatic alignment
- Pressing A sets this to automatic.

### Fine X/Calibration
- Per pixel X value for the camera displacement
- Useful if camera calibration is incorrect or otherwise misbehaving
- Calibration toggles if the default calibration stored on device should be used or ignored

### Left Camera
- Chooses which camera is assigned as the left one
- So far on every model I have tested it has been Outer 2, but if for some reason it is flipped on yours, the option is there

### Align on shot
- Enable or disable camera aligment calibration when taking a picture

### Live Align
- Controls realtime alignment of the camera view for Dual/3D Mode
- On all models, it samples 30 times per second and adjusts accordingly.
- On O3DS, for some reason 400x240 in 3D crashes live align entirely.
- To get around this, 400x240 scaling falls back on the CPU, which is much slower.

## Info
### Calibration
- Displays the calibration pulled from the hardware
- Shows the viewing angle, distance and other factors for the outer cameras

### Stats
- Status checks, displays framerate, time taken
- CPU usage per core (4 on N3/2DS and 2 on O3/2DS)
- GPU usage, time taken, and CMDBUF usage
- VRAM usage
- Linear/Heap usage
- Baseline values for pixel data

### Saving
- Displays current ram usage
- HFR data
- GIF recording data
- Time taken for ecoding/saving/post process
- Time spend on GIFs on core 0

### HFR Timing
- Displays the time taken for frames to arrive
- Also shows errors, skipped draws, and desync events.

### Gallery
### Photos
- View saved photos and replay gifs. The top screen displays the current image, while the bottom screen shows a thumbnail view of 12 total images per page.
- Gifs and 3D pictures are indicated with a small badge on the thumbnail.
- Text near the bottom shows the file name as well as the resolution of the image.

### RAM 
- Shows the currently saved images in memory
- A save button is displayed if frames are in memory.
- When chosen, the option is given to save as a GIF or save each frame as an individual image.

### Info
- Shows the total photo and number, filename, resolution, and size.
- Gifs will display their frame rate and rendering stats.
- Due to decoding not being fast enough for real time rendering, GIFs will buffer for a maximum of 5 seconds before playback begins.
- This is much more prevalent on O3DS, however once all frames are decoded, they will stay in memory to ensure smooth playback

### Notification LED
- Flashing Blue indicates saving data, Red indicates RAM frames and orange indicates low light stacking.

## What do I download?
- The .3DSX is for people who only use the HB Launcher, it is identtical in features to the normal .cia
- The .CIA contains the same as the .3DSX, but installed to the home menu.
- Extended memory uses the 80MB and 172MB Memory modes avalible for Apps on N3DS/O3DS
- Extended memory will take longer to boot, however GIF recording will have more memory and thus be able to save longer clips.
- Extended will also allow for better performance as we have more linear memory to use for recording.

## Memory allocation
- 6MB VRAM (All)
- 16.3MB + 47.7MB (O3DS 64MB)
- 17.4MB + 63.1MB (O3DS 80MB)
- 18.4MB + 107.1MB (N3DS 124MB)
- 53.2MB + 127.7MB (N3DS 172MB)
- Linear memory breaks above 128MB normally, so its the most we can get for now.
- A table showing total frames at maximum resolution per mode is shown below



| Mode| 64MB | 80MB | 124MB | 172MB |
| --- | --- | --- | --- | --- |
| Single | 74 | 100 | 176 | 267 |
| live GIF | 116 | 174 | Indefinite | Indefinite |

