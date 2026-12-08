# Helix fixed-point MP3 decoder (RealNetworks; RPSL/RCSL licence, see LICENSE.txt).
# Source: https://github.com/chmorgan/libhelix-mp3 at commit fb0c06b5 (2023-10-08), the same code
# Espressif ships prebuilt as chmorgan/esp-libhelix-mp3. Files copied unchanged from src/, except:
#   pub/mp3dec.h: MAX_NCHAN is 1 instead of 2. This copy decodes MONO frames only and needs about
#   6 KB less memory. A stereo frame would overrun its buffers, so the caller (mp3_drain in
#   main/assistant.c) checks each frame header and never passes a stereo frame in.
#   real/coder.h: SubbandInfo.vbuf keeps its full size (2 * VBUF_LENGTH), which mono needs too.
idf_component_register(SRC_DIRS "." "real"
                       INCLUDE_DIRS "pub"
                       PRIV_INCLUDE_DIRS "real")
# The stereo code is still compiled (never run) and indexes channel 1: silence the warnings it now gives.
target_compile_options(${COMPONENT_LIB} PRIVATE -w -O2)
