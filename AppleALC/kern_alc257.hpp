//
//  kern_alc257.hpp
//  AppleALC
//

#ifndef kern_alc257_hpp
#define kern_alc257_hpp

#include <Headers/kern_patcher.hpp>

namespace ALC257 {
	void processKext(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);
}

#endif
