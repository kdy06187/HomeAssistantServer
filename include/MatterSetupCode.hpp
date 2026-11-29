#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include "Result.hpp"

// Matter 설정 코드(수동 11·21자리 숫자 또는 QR "MT:…")에서 PIN(setUpPINCode)을 꺼내는 함수의 모양.
// 페어링은 chip-tool이 코드를 직접 해석한다(code-wifi). 여기 결과는 "해석되는 코드인지" 확인과 PIN 마스킹에만 쓴다.
// 실제 구현은 Matter SDK가 필요하므로 hac_drivers(MatterSetupCode.cpp)에 두고, 테스트는 가짜를 넘긴다
using SetupPinParser = std::function<Result<uint32_t>(const std::string& setupCode)>;

// Matter SDK의 ManualSetupPayloadParser(숫자)·QRCodeSetupPayloadParser("MT:")를 쓰는 실제 구현(hac_drivers)
Result<uint32_t> parseSetupPin(const std::string& setupCode);
