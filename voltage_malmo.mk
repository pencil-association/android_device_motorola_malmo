#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)
$(call inherit-product, device/motorola/malmo/device.mk)
$(call inherit-product, vendor/voltage/config/common_full_phone.mk)

PRODUCT_NAME := voltage_malmo
PRODUCT_DEVICE := malmo
PRODUCT_MANUFACTURER := motorola
PRODUCT_BRAND := motorola
PRODUCT_MODEL := moto g85 5G

PRODUCT_BUILD_PROP_OVERRIDES += \
    BuildDesc="malmo_g-user 16 W1UOS36M-W1-ST31 c4123 release-keys" \
    BuildFingerprint=motorola/malmo_g/msi:16/W1UOS36M-W1-ST31/c4123:user/release-keys \
    DeviceName=malmo \
    DeviceProduct=malmo_g

PRODUCT_GMS_CLIENTID_BASE := android-motorola
TARGET_BOOT_ANIMATION_RES := 1920
PRODUCT_MANUFACTURER_FOR_ATTESTATION := Motorola
PRODUCT_BRAND_FOR_ATTESTATION := Moto
PRODUCT_DEVICE_FOR_ATTESTATION := malmo
PRODUCT_NAME_FOR_ATTESTATION := Motorola Moto G85 5G
PRODUCT_MODEL_FOR_ATTESTATION := Motorola Moto G85 5G
