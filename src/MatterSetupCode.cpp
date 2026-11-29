#include "MatterSetupCode.hpp"
#include <iostream>
#include <lib/core/CHIPCore.h>
#include <lib/core/CHIPError.h>
#include <setup_payload/ManualSetupPayloadParser.h>
#include <setup_payload/QRCodeSetupPayloadParser.h>
#include <setup_payload/SetupPayload.h>

// 이 파일만 Matter SDK에 의존한다. 그래서 MatterController는 SDK 없이 빌드·테스트된다
Result<uint32_t> parseSetupPin(const std::string& setupCode) {
    chip::SetupPayload payload;
    // 입력 검증(RequestValidation)이 "MT:" + 영숫자 또는 숫자만 통과시키므로 접두사로 나눈다
    const bool isQrCode = setupCode.rfind("MT:", 0) == 0;
    CHIP_ERROR err = isQrCode ? chip::QRCodeSetupPayloadParser(setupCode).populatePayload(payload)
                              : chip::ManualSetupPayloadParser(setupCode).populatePayload(payload);
    if (err != CHIP_NO_ERROR) {
        // 코드 자체는 비밀값이라 로그에 쓰지 않는다
        std::cerr << "[MatterController] ❌ 설정 코드(" << (isQrCode ? "QR" : "수동") << ") 해석 실패. Error: " << err.Format()
                  << std::endl;
        return Result<uint32_t>::failure(ErrorCode::CommissionFailed, "설정 코드 해석 실패");
    }
    return Result<uint32_t>::success(payload.setUpPINCode);
}
