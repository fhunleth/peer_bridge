all:
	${MAKE} -C src

check:
	${MAKE} -C src
	${MAKE} -C tests check

clean:
	${MAKE} -C src clean
	${MAKE} -C tests clean

.PHONY: all check clean