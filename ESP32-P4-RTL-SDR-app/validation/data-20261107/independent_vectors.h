// Generated synthetic inputs; see independent_vectors.py. No RF output.
#pragma once
#include <cstdint>
namespace DecodeDataFixtures {
inline constexpr uint8_t AprsFrame[]={130,160,164,166,64,64,96,156,96,134,130,152,152,99,3,240,62,82,70,45,83,67,79,80,69,32,65,70,83,75,32,84,69,83,84,227,28};
inline constexpr uint8_t AprsBadFcs[]={130,160,164,166,64,64,96,156,96,134,130,152,152,99,3,240,62,82,70,45,83,67,79,80,69,32,65,70,83,75,32,84,69,83,84,227,24};
inline constexpr char AprsText[]=">RF-SCOPE AFSK TEST";
inline constexpr char SameHeader[]="ZCZC-WXR-RWT-017143+0015-3111200-KILX/NWS-";
inline constexpr char SameBadTimestamp[]="ZCZC-WXR-RWT-017143+0015-9999999-KILX/NWS-";
struct Tone {char digit; uint16_t row,column;};
inline constexpr Tone Tones[]={{'1',697,1209},{'2',697,1336},{'3',697,1477},{'A',697,1633},{'4',770,1209},{'5',770,1336},{'6',770,1477},{'B',770,1633},{'7',852,1209},{'8',852,1336},{'9',852,1477},{'C',852,1633},{'*',941,1209},{'0',941,1336},{'#',941,1477},{'D',941,1633}};
}
