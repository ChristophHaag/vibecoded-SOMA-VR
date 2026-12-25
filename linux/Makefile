CXX := g++
CXXFLAGS := -O2 -g -fPIC -Wall -Wextra -Wno-unused-parameter -std=c++17
LDFLAGS := -shared -Wl,--no-as-needed
LIBS := -ldl -lpthread -lGL -lGLX -lX11 -lcapstone

TARGET := libhpl3vr.so
SRCS := hpl3vr_linux.cpp xr_session.cpp inline_hook.cpp vr_hands.cpp
OBJS := $(SRCS:.cpp=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LIBS)

%.o: %.cpp xr_session.h inline_hook.h vr_hands.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
