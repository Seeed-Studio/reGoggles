/*
 * nvstore — flash-backed persistence for the two reGoggles blocks.
 *
 * Thin wrapper over the vendored FlashStorage library's FlashClass, used
 * with EXPLICIT absolute addresses. The library's FlashStorage(name, T)
 * macro would embed the block inside the app image (and therefore inside
 * one A/B slot), which would lose the configuration on a slot switch --
 * see SPEC §6.5.
 *
 * Erase granularity is one ROW (4 x 256 B = 1 KB): the two blocks live in
 * separate rows so writing one never destroys the other.
 */
#ifndef RG_NVSTORE_H
#define RG_NVSTORE_H

#include <samd21_proto.h>

namespace nv {

bool read_config(rg_config *out);          /* false: blank or CRC failure */
bool write_config(const rg_config *in);    /* erase row + page write      */

bool read_meta(rg_meta *out);
bool write_meta(const rg_meta *in);

} /* namespace nv */

#endif /* RG_NVSTORE_H */