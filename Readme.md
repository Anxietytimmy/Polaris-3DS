# Polaris-3DS

- A 3/2DS camera app with nice features

## Feautures
- Take 640x480 images with all 3 cameras
- Display the camera output and view images at 800px (not avalible on 2DS)
- Control various settings such as exposure bias, noise filtering, and white balance
- Stack camera frames for enhanced quality and noise reduction in low light conditions
- Take 3D images using the outer cameras (N2DSXL and 2DS unavalible)
- Use data from both outer cameras to extend the field of view in Dual mode.
- Extension depends on distance to subject and 3DS model.
- Take pictures from both an outer and the inner camera simultaniously.
- Save images as JPG, PNG or RAW (.DNG).
- Save GIFs from frames dumped into memory.
- Apply various effects to images, simple ones like color filters to denoising and dithering effects
- Cache images into memory, or save a sequence of images into it.
- Choice between Extended memory (80MB/178MB) or normal memory allocation (64/124) in downloads.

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
- Gif saving in this mode will not stitch both together, only saving one camera.

## Image settings
### Auto Exposure/Exposure
- Controls weather the 3DS will automatically adjust exposure and ISO or if it should be disabled
- As of right now, I haven't found a way to manually set exposure/ISO values, so this is as close as it gets
- When using auto exposure, the exposure setting acts as a bias, while without it, it can sometimes influence the final image
- However most of the time it seems to just do nothing at all except when set to a positive value
### White Balance
 - Allows the user to have WB be automatically set or manually set to a desired value

### Noise Filter
- Toggles the camera's default Noise Filter on or off
- Off can reduce the time taken when writing images and is recommend to be off for stacking

### Gif Size
- Save GIFS as full size or half size
- Relative to the saved resolution

### Delete after GIF
- Delete frames in memory after the GIF is done saving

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
- RAM has 16MB for saving images, only really inteded for testing.
- RAM Frames will take as many frames as possible until the memory is full, the images can then be dumped into the SD card if desired.
- Recording frames into memory will allow the user to then save them as a GIF.
- The amount of frames is entirely dependent on the chosen photo mode, resolution and memory mode
- O3DS supports 64 or 80MB modes, while N3DS supports 124 or 178MB modes.

### Shutter sound
- Sets if the shutter sound is active or not

### Clear RAM
- Pressing this resets all images stored in RAM, useful after frames have been written.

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

### Notification LED
- Flashing Blue indicates saving data, Red indicates RAM frames and orange indicates low light stacking.