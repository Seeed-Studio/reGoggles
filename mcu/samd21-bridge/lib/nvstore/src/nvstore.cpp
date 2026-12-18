#include <nvstore.h>

#include <FlashStorage.h>
#include <string.h>

/* Two FlashClass instances pinned to absolute addresses. Page size is read
 * from the part at construction (NVMCTRL PARAM), so this adapts if the
 * variant ever moves to another SAMD21 density. */
static FlashClass cfg_flash((const void *)RG_CFG_FLASH_ADDR, sizeof(rg_config));
static FlashClass meta_flash((const void *)RG_META_FLASH_ADDR, sizeof(rg_meta));

namespace nv {

bool read_config(rg_config *out)
{
	rg_config tmp;

	memset(&tmp, 0, sizeof(tmp));
	cfg_flash.read(&tmp);
	if (!rg_config_valid(&tmp))
		return false;

	*out = tmp;
	return true;
}

bool write_config(const rg_config *in)
{
	rg_config tmp = *in;

	tmp.magic = RG_CFG_MAGIC;
	tmp.layout = RG_CFG_LAYOUT;
	tmp.crc16 = rg_config_crc(&tmp);

	cfg_flash.erase();
	cfg_flash.write(&tmp);

	/* Read back: a flash write that silently failed must not be reported
	 * as success -- the caller resets into the new state right after. */
	rg_config chk;
	memset(&chk, 0, sizeof(chk));
	cfg_flash.read(&chk);
	return rg_config_valid(&chk) && memcmp(&chk, &tmp, sizeof(tmp)) == 0;
}

bool read_meta(rg_meta *out)
{
	rg_meta tmp;

	memset(&tmp, 0, sizeof(tmp));
	meta_flash.read(&tmp);
	if (!rg_meta_valid(&tmp))
		return false;

	*out = tmp;
	return true;
}

bool write_meta(const rg_meta *in)
{
	rg_meta tmp = *in;

	tmp.magic = RG_META_MAGIC;
	tmp.layout = RG_CFG_LAYOUT;
	tmp.crc16 = rg_meta_crc(&tmp);

	meta_flash.erase();
	meta_flash.write(&tmp);

	rg_meta chk;
	memset(&chk, 0, sizeof(chk));
	meta_flash.read(&chk);
	return rg_meta_valid(&chk) && memcmp(&chk, &tmp, sizeof(tmp)) == 0;
}

} /* namespace nv */