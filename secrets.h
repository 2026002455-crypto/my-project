// secrets.h  -- Wi-Fi / Supabase 설정
// ※ 제출용 설정입니다. (Supabase 키는 Publishable key라서 공개 저장소에 올려도 됩니다. Secret key는 절대 넣지 마세요.)
#pragma once

// ---- Wi-Fi (제출용: 과제 지정 Wi-Fi) ----
#define WIFI_SSID        "403CLASS"
#define WIFI_PASSWORD    "403CLASS"

// ---- Supabase ----
// Project Settings > API 에서 확인
#define SUPABASE_HOST    "mtbjecmbmwefsxvmtcjq.supabase.co"   // https:// 없이 호스트만
#define SUPABASE_ANON_KEY "sb_publishable_H3a-Jd3l6ZMFBJZdEYuYnQ_HM9oLDxQ"  // Publishable key
#define SUPABASE_TABLE   "env_alerts"

// 기기 구분용 이름 (DB의 device_id 컬럼에 저장)
#define DEVICE_ID        "esp8266-clock-01"
