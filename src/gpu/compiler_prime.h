#pragma once

#include <windows.h>
#include <d3d12.h>

// The first pipeline a driver compiles itself in a process, rather than makes from a kept blob, can take
// seconds however small it is (measured on one vendor's driver: 2 to 5 s, the next of its size a quarter of a
// second or less). With a warm pipeline store that first compile comes in the middle of the title, with a
// draw waiting for it. This compiles a tiny pipeline no cache holds on a background thread, so that the
// title's loads hide it. Once, with the device, after shader_programs_init.
void compiler_prime(ID3D12Device* device);
