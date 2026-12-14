CC        ?= cc
PYTHON3   ?= python3
VK_CFLAGS ?= $(shell pkg-config --cflags vulkan 2>/dev/null)
VK_LIBS   ?= $(or $(shell pkg-config --libs vulkan 2>/dev/null),-lvulkan)
EWOKOS_DIR ?= ewokos.projects
KUDACC_DIR := $(EWOKOS_DIR)/kudacc
KUDA_DIR   := $(EWOKOS_DIR)/kuda
KUDA_SRC   := $(KUDA_DIR)/libs/kuda/src
KUDA_INC   := $(KUDA_DIR)/libs/kuda/include

CFLAGS    := -std=c99 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -O2 -Wall \
             -I$(KUDACC_DIR)/src -I$(KUDA_SRC) $(VK_CFLAGS)
M0_CFLAGS := -std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -O2 -Wall -Wextra \
             -I$(KUDA_INC) -I$(KUDA_SRC) -I$(KUDACC_DIR)/src $(VK_CFLAGS)

KUDA_CORE_SRCS := $(addprefix $(KUDA_SRC)/, \
    api.c module.c mem.c launch.c stream.c occupancy.c \
    backend_sim.c bsp_default.c cubin.c fatbin.c kfatbin.c qmd.c)

.PHONY: all clean test-rx6600 test-lisuan demo-lisuan demo-rx6600 \
        test-m0-lisuan test-m0-rx6600 test-m0-linux test-linux demo-linux

all: ops_vk.kfatbin test_kuda_vk demos/hello_cuda demos/bench_cuda test_m0_vk

$(KUDACC_DIR)/bin/kudacc $(KUDACC_DIR)/bin/kudacc-vk:
	$(MAKE) -C $(KUDACC_DIR) CFLAGS="-std=gnu99 -O2 -Wall" bin/kudacc bin/kudacc-vk

ops_vk.kfatbin: $(KUDACC_DIR)/bin/kudacc $(KUDACC_DIR)/bin/kudacc-vk
	$(KUDACC_DIR)/bin/kudacc --target lisuan -I$(KUDA_DIR)/libs/kuda/ops \
		-o $@ $(KUDA_DIR)/scripts/ops_all.cu

m0_vector_add.kfatbin: m0_vector_add.cu $(KUDACC_DIR)/bin/kudacc $(KUDACC_DIR)/bin/kudacc-vk
	$(KUDACC_DIR)/bin/kudacc --target lisuan -o $@ m0_vector_add.cu

m0_vector_add_kfatbin.h: m0_vector_add.kfatbin
	$(PYTHON3) -c 'import sys; d=open(sys.argv[1],"rb").read(); \
		print("static const unsigned char m0_vector_add_kfatbin[] = {"); \
		[print("  " + ", ".join(f"0x{b:02x}" for b in d[i:i+12]) + ",") for i in range(0,len(d),12)]; \
		print("};\nstatic const unsigned int m0_vector_add_kfatbin_len = %d;" % len(d))' $< > $@

test_kuda_vk: test_kuda_vk.c kuda_vk.c kuda_vk.h $(KUDA_SRC)/kfatbin.c $(KUDACC_DIR)/src/vk_kuda_image.h
	$(CC) $(CFLAGS) -o $@ test_kuda_vk.c kuda_vk.c $(KUDA_SRC)/kfatbin.c $(VK_LIBS) -lm

test_m0_vk: $(KUDA_DIR)/tests/host/test_m0_conformance.c kuda_vk_bsp.c kuda_vk.c kuda_vk.h \
            m0_vector_add_kfatbin.h $(KUDA_CORE_SRCS)
	$(CC) $(CFLAGS) -DKUDA_VK_INTERNAL_PREFIX -c kuda_vk.c -o kuda_vk_bsp_rt.o
	$(CC) $(M0_CFLAGS) -o $@ $(KUDA_DIR)/tests/host/test_m0_conformance.c \
		kuda_vk_bsp.c kuda_vk_bsp_rt.o $(KUDA_CORE_SRCS) $(VK_LIBS) -lm
	rm -f kuda_vk_bsp_rt.o

demos/hello_cuda: demos/hello_cuda.cu kudacc-cc include/cuda_runtime.h kuda_vk.c kuda_vk.h $(KUDACC_DIR)/bin/kudacc $(KUDACC_DIR)/bin/kudacc-vk
	EWOKOS_DIR="$(EWOKOS_DIR)" ./kudacc-cc demos/hello_cuda.cu -o $@

demos/bench_cuda: demos/bench_cuda.cu kudacc-cc include/cuda_runtime.h kuda_vk.c kuda_vk.h $(KUDACC_DIR)/bin/kudacc $(KUDACC_DIR)/bin/kudacc-vk
	EWOKOS_DIR="$(EWOKOS_DIR)" ./kudacc-cc demos/bench_cuda.cu -o $@

test-rx6600: ops_vk.kfatbin test_kuda_vk
	./run-rx6600.sh

test-lisuan: ops_vk.kfatbin test_kuda_vk
	./run-lisuan.sh

test-m0-lisuan: ops_vk.kfatbin test_m0_vk
	VK_ICD_FILENAMES="/Library/GPUBundles/nvmtl/lisuan_icd.json" KUDA_VK_DEVICE="7G100" \
		./test_m0_vk --module ops_vk.kfatbin

test-m0-rx6600: ops_vk.kfatbin test_m0_vk
	VK_ICD_FILENAMES="/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json" KUDA_VK_DEVICE="RX 6600" \
		./test_m0_vk --module ops_vk.kfatbin

test-m0-linux: ops_vk.kfatbin test_m0_vk
	./test_m0_vk --module ops_vk.kfatbin

test-linux: ops_vk.kfatbin test_m0_vk test_kuda_vk demos/hello_cuda
	./test_m0_vk --module ops_vk.kfatbin
	./test_kuda_vk ops_vk.kfatbin
	./demos/hello_cuda

demo-linux: demos/hello_cuda
	./demos/hello_cuda

demo-lisuan: demos/hello_cuda
	VK_ICD_FILENAMES="/Library/GPUBundles/nvmtl/lisuan_icd.json" ./demos/hello_cuda

demo-rx6600: demos/hello_cuda
	VK_ICD_FILENAMES="/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json" KUDA_VK_DEVICE="RX 6600" ./demos/hello_cuda

clean:
	rm -f test_kuda_vk test_m0_vk kuda_vk_bsp_rt.o ops_vk.kfatbin m0_vector_add.kfatbin m0_vector_add_kfatbin.h demos/hello_cuda demos/bench_cuda
