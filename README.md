디지털 시계 기능 시연
https://youtu.be/5RyFxTkvxYE

## 파일 구성

| 파일 | 설명 |
|---|---|
| `디지털시계_보고서.docx` | 프로젝트 보고서 (MS Word) |
| `index (3).html` | 원격 제어 대시보드 웹사이트 소스 (알람 설정, 경고 기록 조회, 사용 설명 도움말 포함) |
| `submission.zip` | 소스 전체 압축 파일 |
| `README.md` | 파일 구성 안내와 기능 시연 영상 링크 |

### submission.zip 안의 구성

- `esp8266/env_alert_clock/`: ESP8266 제어 소스 (`env_alert_clock.ino`, `secrets.h`, Wi-Fi SSID `403CLASS` / Password `403CLASS`)
- `web/index.html`: 대시보드 웹사이트 소스
- `database/`: Supabase 테이블 생성 SQL
- `docs/`: 보고서, 시스템 구성도, 만능기판 배치도
- `tools/`: LCD 테스트, I2C 주소 스캔, Wi-Fi 스캔 예제
