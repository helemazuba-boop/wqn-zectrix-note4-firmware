#pragma once

namespace wqn {

// Pure protocol codecs only; safe before business tasks or storage mounting.
bool RunStorageRestartContractSelfTest();
bool RunContractFixtureSelfTest();

}  // namespace wqn
