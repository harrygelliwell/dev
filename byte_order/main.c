#include <iostream>
#include <cstdint>
#include <array>
#include <cstring>
#include <bitset>

#define let const auto

int main() {
   uint32_t nr = 12;
   std::array<uint8_t,4> arr;
   memcpy(arr.data(), &nr, sizeof(nr));
   for (let& byte : arr) { std::cout << std::bitset<8>(byte) << " " ;}	
}
