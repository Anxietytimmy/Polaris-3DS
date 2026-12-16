#ifndef POLARIS_IRLED_H
#define POLARIS_IRLED_H

#include <3ds.h>

// Manual toggle for IR LED on N3DS.
// As it turns out, the front camera on N3DS is very sensitive to IR, like extremely so.
// My best guess is that it just lacks an IR filter entirely, and this is only on N3DS.
// To be fair, N3DS also has different cameras than every other model (at least N3DSXL does, I don't have a N3DS)

// False on N2DSXL
void irledInit(bool allowed);   
void irledExit(void);
// False on non N3DS/N3DSXL
bool irledSupported(void);      
bool irledOn(void);
// False if power on failed
bool irledSet(bool on);   
// update 3D when LED is enabled      
void irledUpdate(bool stereo);  
// Call when cameras reactivate 
void irledRefresh(void);
#endif
 