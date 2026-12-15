#include "common/known_inputs.h"

namespace ac4::inputs {

// Verified 2026-12-13 against the BLUS31194 01.00 disc and RPCS3 0.0.43 decryptions.
const Known kParamSfo = {"PARAM.SFO", "502e1c00f75901af7e8d72da9f7af8f743cb6b91348ef56dc0945b2b81d0f38e", 1092};
const Known kEbootBin = {"EBOOT.BIN", "d832c502b4938e2396b676319b35c997721a8a73c27c354f03974fd5b5e7a884", 12350128};
const Known kEbootElf = {"EBOOT.elf", "58242fdddb81afdc4ef5ad29cd29efbb4b2886a4dabeba4c456ce02ad3c57b3d", 31446192};

const Known kFlashAtrac = {"flashATRAC.pic", "1edf54e1323dd736b71958ca56307d536dedc7c05ccb0dd3b2a3be1af5b50e30", 35131};
const Known kFlashMp3 = {"flashMP3.pic", "adbd993483a41f53c994e080665fb5fbf36af783956d0e4ded30057b8b4e894a", 69695};

const Known kPup493 = {"PS3UPDAT.PUP", "158471fd834f8ea8036136b6aab43cd86c7ba73d79ca30e0af3c0fe0001cf365", 206197916};

// Load order = slot order (tools/prep_lle.py, acvd-prep import, emit --module): never reorder.
const char* const kModules[kModuleCount] = {"libsre",  "libsail",  "libpamf",       "libdmux",   "libdmuxpamf", "libadec",
                                            "libvpost", "libatrac3plus", "libatxdec", "libat3dec",   "libspurs_jq"};

namespace {

// RPCS3's decryptions of the 4.93 modules (the same files for every game; the first 10 match the
// AC4 port's list).
const Known kModules493[kModuleCount] = {
    {"libsre.prx", "9e7ee6edc99b1d372686cf927b883b18f19ed4d32d1faf35e214cca4ae0737b6", 239344},
    {"libsail.prx", "ac33b80980d45113d887c868ff02619dc145e8a80bc102749a31fbd750431bbb", 203400},
    {"libpamf.prx", "363d9681d7f24201b1dfb9cc8714e7182a72a25a57734db2a7e1c3dccad09646", 21336},
    {"libdmux.prx", "2a53cad71a50e2042a7f78ff61675e99deebbdb0be57ab6fdeeaf85b224ca918", 13000},
    {"libdmuxpamf.prx", "792e1fd566717b15a6f5a270cbcb3092ce84abc7f562632fcc1bc580b5960579", 54152},
    {"libadec.prx", "88a8f75b97f59930c88695e4436383300f2112badfa44ea4e6dccad6eda60f61", 65552},
    {"libvpost.prx", "19953feeb9af6858b3cbfaca76bbda1d49ee78216d214ee9cdce7191b361308a", 347552},
    {"libatrac3plus.prx", "85b16a71db983ba298c881d4f439e0930969a1455d07fbebbe59ea4a3df04151", 20792},
    {"libatxdec.prx", "cad06f3a72111aca8f4d6a9c7397310a40a9ef98c703406a75935aaa422f1da1", 183600},
    {"libat3dec.prx", "67f51c3a556fef540ca5da15b1f7560d949640a7607fe4629c3c767264b6ad1b", 52200},
    {"libspurs_jq.prx", "dfe0a5b8fb7dec1cf15573db03a30b155948b39d61465feb384d4e64b613f641", 74864},
};

// Other versions' decryptions that differ from 4.93 (the other modules are identical there).
struct Other {
  const char* module;
  const char* sha256;
  const char* version;
};
const Other kOtherVersions[] = {
    {"libsre", "74a023767aae35838f26ef1a846806caad438a041a06ba16b1165050aa403e8e", "4.89"},
    {"libsail", "837e2c5a2d53b344b897aa99573ba4c776417d5359970e5a6d23fda9d2fa3441", "4.89"},
    {"libadec", "c3682f6109b1ecf49871b4550464164524dfe39ccea142299d7564565313bee2", "4.89"},
};

}  // namespace

const Known* module(const std::string& name) {
  for (int i = 0; i < kModuleCount; ++i)
    if (name == kModules[i]) return &kModules493[i];
  return nullptr;
}

std::string module_other_version(const std::string& name, const std::string& sha256) {
  for (const Other& o : kOtherVersions)
    if (name == o.module && sha256 == o.sha256) return o.version;
  return "";
}

}  // namespace ac4::inputs
