#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

PRODUCT_MAKEFILES := \
    $(LOCAL_DIR)/lineage_malmo.mk \
    $(LOCAL_DIR)/voltage_malmo.mk

COMMON_LUNCH_CHOICES := \
    lineage_malmo-cp2a-userdebug \
    voltage_malmo-cp2a-userdebug
