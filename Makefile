target  = libuzsmalloc.so
cc      = g++
LDFLAGS = -shared -fPIC
LIBS    = -ldl -lz -lpthread -llzo2 -llz4

all: $(target)

$(target): ./src/*.cc ./src/*.h
		$(cc) -w -g $(LDFLAGS) $(filter-out %.h,$^) -o $@ $(LIBS)

clean:
		rm -rf *.so *.o uzswap_* ./test/uzswap_*