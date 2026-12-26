CC     := clang
AR     := ar
CFLAGS := -std=c11 -D_DARWIN_C_SOURCE -O2 -Wall -Wextra -Werror

.PHONY: all runtime test e2e clean friday-deploy

all: runtime build/regret regret

runtime: build/libregret_rt.a

build/libregret_rt.a: runtime/regret_rt.c runtime/regret_rt.h
	mkdir -p build
	$(CC) $(CFLAGS) -c runtime/regret_rt.c -o build/regret_rt.o
	rm -f $@
	$(AR) rcs $@ build/regret_rt.o

build/regret: package.blood $(wildcard src/*.blood)
	blood build -o $@

# ./regret is a copy of the binary, not a link: Blood refuses to load a package
# that contains a symlink. It finds the runtime in ./build beside itself.
regret: build/regret
	rm -f $@
	cp build/regret $@

friday-deploy: build/friday-deploy

# The binary embeds both fixtures as its default terms.
build/friday-deploy: regret build/libregret_rt.a $(wildcard examples/friday_deploy.*)
	./regret build examples/friday_deploy.oops -o build/friday-deploy

test: all
	blood check
	blood lint
	blood test
	./tests/e2e.sh

e2e: all
	./tests/e2e.sh

clean:
	rm -rf build
	rm -f regret
