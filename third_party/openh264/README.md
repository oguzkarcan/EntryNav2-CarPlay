# OpenH264, decoder only

Files of https://github.com/cisco/openh264, tag v2.6.0: `codec/api`, `codec/common` and
`codec/decoder`, without the encoder, the tests and the assembler for other processors. Two-clause BSD
licence, see LICENSE. Built from source; Cisco's own binary is not used.

One change, in `decoder/core/src/manage_dec_ref.cpp` (`AddLongTermToList`): a picture kept as a long-term one by MMCO 3
or 6 gets its LongTermPicNum, the frame index. Without it `WelsReorderRefList2` (High profile with CABAC) did not find
the picture the stream names and drew on another one. The iPhone's map does that about every sixth picture.

Used for the phone's cluster map (stream type 111, 672x384), see `src/platform/cluster_map_decoder.cpp`.
