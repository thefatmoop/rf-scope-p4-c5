"""Use the SDK's own esptool module for Windows image generation."""
import os
Import('env')
if os.name == 'nt':
    env.Replace(OBJCOPY='"$PYTHONEXE" -m esptool')
