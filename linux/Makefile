CC := gcc
CXX := g++
CFLAGS := -O2 -g -fPIC -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter -std=c11
CXXFLAGS := -O2 -g -fPIC -Wall -Wextra -Wno-unused-parameter -std=c++17
LDFLAGS := -shared -Wl,--no-as-needed
LIBS := -ldl -lpthread -lGL -lGLX -lX11 -lcapstone -lm

TARGET := libhpl3vr.so
SRCS := hpl3vr_linux.cpp xr_session.cpp inline_hook.cpp vr_hands.cpp vr_physics.cpp vr_comfort.cpp vr_smaa.cpp vr_mirror.cpp vr_hud.cpp vr_interact.cpp vr_inventory.cpp
OBJS := $(SRCS:.cpp=.o) audio_s.o

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LIBS)

%.o: %.cpp xr_session.h inline_hook.h vr_hands.h vr_physics.h vr_comfort.h vr_smaa.h vr_mirror.h vr_hud.h vr_interact.h vr_inventory.h ../source/authored_grips_el.inc ../source/shoulder_geometry_fy.inc ../source/shoulders_core_r.inc ../source/smaa_shader_iu.inc ../source/desktop_combine_core_hq.inc ../source/hint_anchor_hs.inc ../source/terminal_sweep_hr.inc ../source/terminal_touch_hs.inc
	$(CXX) $(CXXFLAGS) -c -o $@ $<

audio_s.o: ../source/audio_s.c audio_deps_linux.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET)

fetch-phonon:
	@set -e; \
	tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	curl -fsSL "https://github.com/ValveSoftware/steam-audio/releases/download/v4.8.1/steamaudio_4.8.1.zip" -o "$$tmp/steamaudio.zip"; \
	python3 -c 'import zipfile,sys; z=zipfile.ZipFile(sys.argv[1]); m=[n for n in z.namelist() if n.endswith("linux-x64/libphonon.so")][0]; open("libphonon.so","wb").write(z.read(m)); print("Extracted", m)' "$$tmp/steamaudio.zip"; \
	chmod +x libphonon.so

.PHONY: all clean fetch-phonon
