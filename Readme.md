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
- Unlock various manual configuration options such as shutter and gain
- Record content at 58FPS.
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

## 58FPS
- 58FPS is avalible Single,Dual and 3D modes. In Dual/3D its closer to 55FPS
- This mode forces a shutter speed at or below 1/60, being darker and noiser by nececity
- 58FPS is done by only reading half of the avalible rows, with two variants to choose from
- Whole view keeps the aspect ratio, however it drops resolution to 320x232, post processed back to 640x464, GIFs are saved at the orinal resolution
- Middle is instead 640x240, cutting the vertical FOV in half
- When switching into this mode, the camera will meter at 33ms before switching over to 58fps.
- Brightness adjustments are controlled via the same method as normal pictures
- Low light staking is disabled

### IR LED
- Only avalible on N3DS/N3DSXL
- Face tracking on N3DS is facilitated in low light conditions by an Infrared LED on the side of the front camera.
- This also results in the front camera on these models being extremely sensitive to infrared light
- Not only does this result in some very intersting captures outdoors, but it also meanas that a surpringly good night vision experience.

### Distance/Fine X
- Only shown in modes that use both outer cameras
- Distance is a toggle which causes a more granular alignment measurement for the cameras
- Fine X allows for adjusting the offsets of camera alignment manually, by 2px in either direction

## Photo settings
### Auto Exposure/Exposure
- Controls weather the 3DS will automatically adjust exposure and ISO or if it should be disabled
- When using auto exposure, the exposure setting acts as a bias, while without it, it can sometimes influence the final image
- However most of the time it seems to just do nothing at all except when set to a positive value
- In HFR mode, it is enabled for one second before locking, with Manual set to -5.

### Shutter speed/ISO
- Shown when disabling auto exposure
- Functional in all modes except for Front+back/HFR , shutter goes from 0.5ms->1000ms.
- ISO goes from 100->1600
- Hold uses auto exposure for that given target
- Independent of settings, the camera will still meter for white balance

### White Balance
 - Allows the user to have WB be automatically set or manually set to a desired value

### Noise Filter
- Toggles the camera's default Noise Filter on or off
- Off can reduce the time taken when writing images and is recommend to be off for stacking
- Forced off for HFR.

### Night mode
- Uses Nintendo's official night mode, which raises gain to 4x on O3DS or 6x on N3DS
- Adds pretty heaviy noise
- Not used when manual exposure/gain control is enabled

### Clear RAM
- Shows how much memory is in use by photos in memory or frames
- Pressing it will clear everything in it.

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


## Info

## View tab
### Stats
- Displays current statistics of the app
- Shows current frame rate, CPU time per frame, CPU usage per core
- GPU usage, GPU frame time, cmdbuf usage
- VRAM, Heap, Linear usage
- Overflows and skipped camera frames
- Base values for live align, as well as the current shift in px and % increase

### Saving
- Displays stats of currently saving or last saved process.
- Shows how many phots are in memory as well as used space
- Time taken saving, as well as time taken per saving process
- Amount of photos in file

### Calibration
- Displays calibration values of the two outer caneras
- Useful for determining distance issues, or corrupt information

### HFR Timing
- Only displayed if HFR is used
- Displays the time taken per camera for frames to arrive, the offset, shown vs skipped and buffer errors

## Settings

## Saving

### Save to/ Photo format
- Choice of saving to SD directly or into a small pool in memory for testing
- Choice of saving as JPG or PNG

### JPG Quality
- Only visible if saving as JPG
- Configurable from 50-100
- Colors are saved at half res below 90, default is 92

### Save RAW
- Toggles saving a .DNG file or not. 

### Shutter sound
- Controls if the camera makes a sound when a picture is taken

### Remember settings
- Settings are saved to /Polaris/config.ini
- If disabled, then settings will be their defaults when the app is opened again
- If enabled, then every setting will be retained on the next boot

## GIF

### Live GIF/Compress Frames
- Live GIF will attempt to save GIF data as it is being recorded. 
- If this is not used, then frames will be recorded until memory is exhausted
- Recomended to be left on as it extends recording time by 20% even in the wrost cases
- Compress frames will use very basic compression to try to fit more recording time.
- In certain scenarions, especially on O3DS it can worsen performance if used in combination with Live GIF
- For O3DS, Live GIF + Compression can be used with at least a 10% increase to recording time
- N3DS will see about a 20-50% increase in time, if not being sustained outright

### Gif Size/Clear after save/60FPS GIF's
- Gif size sets the saved resolution of the GIF, either 50% or full
- Works off the base resolution (ie 640x480 -> 320x240)
- 60FPS GIFs sets how recordings from HFR and 58FPS modes are saved
- To make a long story short 60fps in a GIF is all over the place.
- Full speed will keep every frame, 50fps discards frames but is the most compatible
- Many browsers will play at half rates instead of proper 60
- Slow 0.5x will keep every frame but force playback to half speed to get a pretty terrible slow mo effect
- Clear after save controls if the user is prompted as to what to do when frames are finished saving if not using live GIF
- Ask will always pop up a dialog asking if frames should be cleared, Always and never are self explainitory

## Display

### Top Screen
- Controls the resolution of the top display
- On all 3DS consoles except the 2DS, a 800px mode is avalible
- Normally, only a 400x240 mode is used, with 3D technically using 800px, but splitting it into 400px per eye.
- This will instead display 2D content in the 800px window, allowing for sharper everything for almost no performance cost
- Will be forced to 400 for 3D to function, and will not be displayed on 2DS
- Can in some occasions cause worse GPU performance under very specific cirumstances

### Front + Back view
- Controls how front + back images are previewed and saved
- Insert will display the front camera as a small window in the bottom right of the preview, and save the images as seperate files
- Side by side will combine the two and display them side by side, stitching both and saving only one file

### Status monitor
- When enabled, it replaces the battery life indicator for a small status monitor
- It displays current CPU/GPU/RAM/Battery stats
- usage is refreshed every 100ms, while the battery is refreshed every 1 sceond
- It will persist in the gallery as well

## Dual/3D

### Calibration/Left Camera
- Controls if hardware calibration data is used or not
- Should always be enabled except for edge cases
- Left camera controls which outer camera is considered the left one.
- In every singel model I have tested, it has always been Outer2, but if yours is different for whatever reason, the option is there

### Align on shot/Live align
- Align on shot will run alignment for cameras once a picture is taken.
- Disabling will rely on either manual calibration or the last alignment 
- Live align will scan the cameras to alight depending on the current scene in real time. 
- It will also run while recording. 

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

