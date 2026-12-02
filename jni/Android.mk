LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE    := SquadCarSteal
LOCAL_SRC_FILES := main.cpp $(subst $(LOCAL_PATH)/,,$(wildcard $(LOCAL_PATH)/mod/*.cpp))
LOCAL_C_INCLUDES += $(LOCAL_PATH)
LOCAL_CPPFLAGS  += -std=c++17 -O2 -DNDEBUG -DAML32 -fno-exceptions -fno-rtti
LOCAL_CFLAGS    += -mfloat-abi=softfp
LOCAL_LDLIBS    += -llog
include $(BUILD_SHARED_LIBRARY)
