INSTALL_BIN := corm cormd
all := libcorm corm cormd test test_extended test_multivalue test_record test_persist rec_test rec_axis_test rec_axis_store_test rec_cli_test cormr_test test_htok rec_axis_bench bench_multivalue bench_rec

LDLIBS := -lstele
LDLIBS-libcorm := -lxxhash -lstele
LDLIBS-libcorm-Linux := -Wl,-rpath,'$$ORIGIN'
LDLIBS-libcorm-Windows := -lmman
install-dep-dlls-Windows := libmman.dll
LDLIBS-bench_multivalue := -lcorm
LDLIBS-bench_rec := -lcorm
LDLIBS-rec_axis_bench := -lcorm
LDLIBS-test := -lcorm
LDLIBS-test_extended := -lcorm
LDLIBS-test_multivalue := -lcorm
LDLIBS-test_record := -lcorm
LDLIBS-test_persist := -lcorm
LDLIBS-rec_test := -lcorm
LDLIBS-rec_axis_test := -lcorm
LDLIBS-rec_axis_store_test := -lcorm -lstele
LDLIBS-rec_cli_test := -lcorm
LDLIBS-cormr_test := -lcorm
LDLIBS-test_htok := -lcorm -lstele
LDLIBS-corm := -lcorm -lstele
LDLIBS-corm-Linux := -Wl,-rpath,'$$ORIGIN/../lib'
LDLIBS-corm-Windows := -lws2_32
LDLIBS-cormd := -lcorm -lstele
LDLIBS-cormd-Linux := -Wl,-rpath,'$$ORIGIN/../lib'
LDLIBS-cormd-Windows := -lws2_32 -lpsapi
LDLIBS-save_test := -lcorm
LDLIBS-librec_axis_mock := -lcorm
LDLIBS-librec_axis_fold := -lcorm

libcorm-obj-y := src/idm.o src/rec.o src/rec_axis.o src/rec_cli.o src/htok.o

CFLAGS += -g

WASM_SRCS := src/rec.c
WASM_GLOBAL_BASE := 65536
WASM_EXPORTS := cormr_set_new cormr_set_push cormr_set_seal cormr_set_count cormr_set_at cormr_set_intersect cormr_set_union cormr_set_subtract cormr_set_free cormr_rank_new cormr_rank_push cormr_rank_sorted cormr_rank_free

include ttypt/include.mk

# Test-only rec_axis plugins (dlopen'd by test-cli.sh / test-roster.sh / test-shortcircuit.sh; kept out of installed LIB)
TEST_AXES := lib/librec_axis_mock.${SO} lib/librec_axis_fold.${SO} lib/librec_axis_plain.${SO} lib/librec_axis_probe.${SO} \
	lib/libstub.${SO} lib/libzed.${SO}

REC_AXIS_SIMPLE := lib/librec_axis_mock.${SO} lib/librec_axis_fold.${SO} lib/librec_axis_plain.${SO} lib/librec_axis_probe.${SO}
lib/librec_axis_mock.${SO}: src/librec_axis_mock.c
lib/librec_axis_fold.${SO}: src/librec_axis_fold.c
lib/librec_axis_plain.${SO}: src/librec_axis_plain.c
lib/librec_axis_probe.${SO}: src/librec_axis_probe.c
${REC_AXIS_SIMPLE}: lib/libcorm.${SO} lib
	${cc} ${CFLAGS} ${CFLAGS-LIB} -shared -o $@ ${@:lib/%.${SO}=src/%.c} ${LDFLAGS} -lcorm

lib/libstub.${SO}: src/librec_axis_stub.c lib/libcorm.${SO} lib
	${cc} ${CFLAGS} ${CFLAGS-LIB} -shared -o $@ src/librec_axis_stub.c ${LDFLAGS} -lcorm

lib/libzed.${SO}: src/librec_axis_zed.c lib/libcorm.${SO} lib
	${cc} ${CFLAGS} ${CFLAGS-LIB} -shared -o $@ src/librec_axis_zed.c ${LDFLAGS} -lcorm

all: ${TEST_AXES}

test: all
	./test.sh
	./test-cli.sh
	./test-roster.sh
	./test-fanout.sh
	./test-shortcircuit.sh
	@if [ -d ../libjoint/lib ]; then ./test-real.sh && ./test-mm.sh; else echo "Skipping inter-library integration tests in standalone build"; fi

bench: all
	LD_LIBRARY_PATH=./lib ./bin/bench_multivalue

