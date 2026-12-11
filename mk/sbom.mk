#
# sbom.mk
#
# CycloneDX SBOMs for the native and wasm builds, see scripts/sbom/.
# Licence texts are read from the working tree, so SBOM_REF must be what is
# checked out, with the submodules initialised.
#

SBOM_DIR     := $(BUILD_BASE)/sbom
SBOM_REF     ?= HEAD
SBOM_VERSION ?= $(AVS_VERSION)

.PHONY: sbom-avs-native sbom-avs-wasm sbom_clean
sbom-avs-native sbom-avs-wasm: sbom-%:
	@OUT=$(SBOM_DIR) scripts/sbom/run.sh $* . $(SBOM_REF) $(SBOM_VERSION)

sbom_clean:
	@rm -rf $(SBOM_DIR)
