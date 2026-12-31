// OE340 R7 X2: minimal SPIR-V validator entry point for Android arm64.
// Built against the repo's dependencies/spirv-tools static lib because upstream
// disables executables on ANDROID. Validates a .spv under SPV_ENV_VULKAN_1_1
// (matches Adreno 650's Vulkan 1.1 driver), which applies the Vulkan-specific
// validation rules on top of the core SPIR-V rules.
#include "spirv-tools/libspirv.h"

#include <cstdio>
#include <cstdint>
#include <vector>

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		fprintf(stderr, "usage: %s file.spv [more.spv ...]\n", argc > 0 ? argv[0] : "spvval");
		return 2;
	}
	int ret = 0;
	for (int i = 1; i < argc; ++i)
	{
		FILE* f = fopen(argv[i], "rb");
		if (!f)
		{
			perror(argv[i]);
			ret = 2;
			continue;
		}
		std::vector<uint32_t> words;
		uint32_t w;
		while (fread(&w, 4, 1, f) == 1)
			words.push_back(w);
		fclose(f);
		spv_context ctx = spvContextCreate(SPV_ENV_VULKAN_1_1);
		spv_diagnostic diag = nullptr;
		spv_result_t r = spvValidateBinary(ctx, words.data(), words.size(), &diag);
		if (r == 0)
			printf("VALID: %s (%zu words)\n", argv[i], words.size());
		else
		{
			printf("INVALID(%d): %s (%zu words)\n", (int)r, argv[i], words.size());
			if (diag)
				printf("pos: line=%zu col=%zu index=%zu\n", diag->position.line, diag->position.column, diag->position.index);
			ret = 1;
		}
		spvDiagnosticDestroy(diag);
		spvContextDestroy(ctx);
	}
	return ret;
}
