#pragma once

// 등록 정보(chip-tool 저장소·등록 파일) 복사 결과. Busy는 chip-tool이 쓰는 중이라 복사하지 않았다는 뜻
enum class CopyOutcome { Copied, Busy, Failed };
