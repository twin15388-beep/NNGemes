/* NZL Studio - the one number that ties a binary to the source it came from.
 *
 * WHY: on 2026-12-01 the owner pasted
 *     [classes] run 0: rva=0x70FD688 slots=330074
 *     [classes] relocation checked 279552 slots, 0 of 7 classes found by name
 *     [NZL] Profile class check failed: Game
 * and neither of those `[classes]` strings exists anywhere in this repository's
 * history - the exe in his folder was not built from this branch, so every fix
 * written here was being tested against a binary nobody could identify. A hash in
 * the CMake cache does not help when git is not in PATH on his machine (that is
 * why his logs always said build=dev). This constant is part of the source, so it
 * cannot disagree with it.
 *
 * Rules: bump NZL_SOURCE_ROUND in every round that changes behaviour, and keep
 * NZL_SOURCE_ID short - it is printed in every overlay status line (the thing
 * that gets pasted), so a missing or wrong tag is immediately visible.
 */
#ifndef NZL_NZL_VERSION_H
#define NZL_NZL_VERSION_H

#define NZL_SOURCE_ROUND 24
#define NZL_SOURCE_ID    "r24"

#endif /* NZL_NZL_VERSION_H */
