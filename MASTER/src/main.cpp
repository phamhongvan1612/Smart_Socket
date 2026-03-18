#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <SoftwareSerial.h>
#include <MD5Builder.h>
#include <ArduinoJson.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include "AudioGeneratorWAV.h"      
#include "AudioOutputI2SNoDAC.h"
#include "AudioFileSourceLittleFS.h"

const char* mqtt_server = "103.216.117.71";
const int   mqtt_port = 2003;
const char* mqtt_user = "admin";
const char* mqtt_pass = "eRJnNu43_-e_nlSTT-JQtw";

#define OPTO_PIN D0       
#define BUTTON_PIN D5     // Nút xác thực RS485
#define TX_PIN D6         
#define RX_PIN D7         
#define DE_RE_PIN D8      

#define I2C_ADDR_1 0x50   
#define I2C_ADDR_2 0x51   

// --- CẤU HÌNH DOUBLE RESET DETECTOR (DRD) ---
#define DRD_MAGIC_NUMBER 0xD0D01234 // Mã bí mật lưu vào RTC
#define DRD_TIMEOUT 3000            // Thời gian chờ 3 giây
uint32_t rtcData;
bool isDoubleReset = false;
bool drdCleared = false;

WiFiClient espClient;
PubSubClient client(espClient);
SoftwareSerial rs485(RX_PIN, TX_PIN);

String myMAC = "";

// CÁC TOPIC CHUẨN
String topicStatus = "";
String topicCmd = "";
String topicTelemetry = "";
String topicEvent = "";
String topicHeartbeat = ""; 

// --- QUẢN LÝ ÂM THANH ---
AudioGeneratorWAV *wav = NULL;             
AudioFileSourceLittleFS *file = NULL; 
AudioOutputI2SNoDAC *out = NULL;

void playAudio(String filename) {
  if (wav == NULL || out == NULL) return; // Bảo vệ nếu hệ thống âm thanh chưa khởi tạo
  
  if (wav->isRunning()) {
    wav->stop();
  }
  if (file != NULL) {
    delete file;
    file = NULL;
  }
  
  file = new AudioFileSourceLittleFS(filename.c_str());
  if (file->isOpen()) {
    Serial.println("[AUDIO] Đang phát: " + filename);
    wav->begin(file, out);
  } else {
    Serial.println("[AUDIO] LỖI: Không tìm thấy " + filename);
    delete file;
    file = NULL;
  }
}

// --- QUẢN LÝ PHIÊN SẠC ---
struct SessionData {
  String sessionId = "";
  float limitKwh = 0.0;
  uint32_t limitSecs = 0;
  unsigned long lastTelemetryTime = 0;
};

SessionData session1, session2;
unsigned long lastI2CPoll = 0;
unsigned long lastMqttReconnect = 0; 
unsigned long lastHeartbeatTime = 0; 
bool isChargingID1 = false, isChargingID2 = false; 

// --- RS485 Auth ---
#define AUTH_TIMEOUT 60000       
#define SEND_INTERVAL 500        
const String SECRET_KEY = "MY_SMART_SOCKET_KEY_2026"; 
enum AuthState { IDLE, AUTHENTICATING, AUTH_SUCCESS };
AuthState currentState = IDLE;
unsigned long authStartTime = 0, lastSendTime = 0;
String expectedHash = "", currentChallengeStr = "";
bool lastButtonState = HIGH; 

String generateMD5(String payload) {
  MD5Builder md5; md5.begin(); md5.add(payload); md5.calculate(); return md5.toString();
}

void sendRS485(String payload) {
  while(rs485.available()) rs485.read(); // Clear rác đệm
  digitalWrite(DE_RE_PIN, HIGH); 
  delay(5); // Chờ MAX485 chuyển trạng thái
  rs485.println(); rs485.println(payload); 
  rs485.flush();
  delay(5); // Chờ byte cuối cùng đẩy đi xong mới hạ chân xuống LOW
  digitalWrite(DE_RE_PIN, LOW);
  Serial.println("[MASTER RS485 TX] " + payload); 
}

// =========================================================
// HÀM ĐỌC I2C AN TOÀN (Lọc nhiễu, chống NaN, chống kẹt)
// =========================================================
bool readI2CSafe(uint8_t addr, float &v, float &a, float &p, float &remWh, uint32_t &remS) {
  if (Wire.requestFrom((uint8_t)addr, (uint8_t)20) != 20) return false;
  
  uint8_t rx[20]; bool allFF = true;
  for(int i=0; i<20; i++) {
    rx[i] = Wire.read();
    if(rx[i] != 0xFF) allFF = false;
  }
  
  if(allFF) return false; // Lỗi đứt dây hoặc Slave đang bận
  
  memcpy(&v, &rx[0], 4); memcpy(&a, &rx[4], 4); memcpy(&p, &rx[8], 4);
  memcpy(&remWh, &rx[12], 4); memcpy(&remS, &rx[16], 4);
  
  if(isnan(remWh) || remS > 100000000) return false; 
  return true;
}

// Bơm điện xuống CH32
bool sendChargeToI2C(uint8_t address, float kwh, uint32_t secs) {
  float wh_to_send = (kwh > 0.001f) ? (kwh * 1000.0f) : 9999999.0f; 
  uint32_t secs_to_send = (secs > 0) ? secs : 99999999;            
  
  if (kwh <= 0.001f && secs == 0) {
      wh_to_send = 0.0f; secs_to_send = 0;
  }

  Wire.beginTransmission(address);
  Wire.write((uint8_t*)&wh_to_send, 4); 
  Wire.write((uint8_t*)&secs_to_send, 4);
  bool success = (Wire.endTransmission() == 0);
  
  if (success) Serial.printf("[MASTER I2C TX] Đã ghi lệnh tới 0x%02X\n", address);
  else Serial.printf("[MASTER I2C LỖI] Không thể ghi tới 0x%02X!\n", address);
  return success;
}

// Hàm đọc chỉ số chốt và gửi Event STOPPED
void readFinalAndSendStop(int socketIndex, uint8_t i2cAddr, SessionData &session, String reason) {
  float v = 0.0f, a = 0.0f, p = 0.0f, remWh = 0.0f; uint32_t remS = 0;
  float usedKwh = 0.0f; uint32_t usedSecs = 0;

  if (readI2CSafe(i2cAddr, v, a, p, remWh, remS)) {
      if (session.limitKwh > 0.001f) usedKwh = session.limitKwh - (remWh / 1000.0f);
      else usedKwh = (9999999.0f - remWh) / 1000.0f;

      if (session.limitSecs > 0) usedSecs = session.limitSecs - remS;
      else usedSecs = 99999999 - remS;

      if (usedKwh < 0) usedKwh = 0;
  } else {
      usedKwh = session.limitKwh; usedSecs = session.limitSecs;
  }

  // 1. GỬI TELEMETRY CHỐT HẠ NGAY LÚC STOP
  StaticJsonDocument<256> docTel;
  docTel["hardwareId"] = myMAC;
  docTel["socketIndex"] = socketIndex;
  docTel["sessionId"] = session.sessionId;
  
  String eStr = String(usedKwh, 4);
  String vStr = String(v, 2);
  String aStr = String(a, 2);
  
  docTel["energyKwh"] = serialized(eStr);
  docTel["uptimeSecs"] = usedSecs;
  docTel["voltage"] = serialized(vStr);        
  docTel["ampe"] = serialized(aStr);        
  
  String telPayload; serializeJson(docTel, telPayload);
  client.publish(topicTelemetry.c_str(), telPayload.c_str());
  Serial.println("[TELEMETRY FINAL] " + telPayload);

  // 2. GỬI EVENT JSON STOPPED
  StaticJsonDocument<256> docEvent;
  docEvent["event"] = "SESSION_STOPPED";
  docEvent["sessionId"] = session.sessionId;
  docEvent["energyTotalKwh"] = usedKwh;
  docEvent["uptimeTotalSecs"] = usedSecs;
  docEvent["reason"] = reason;

  String evtPayload; serializeJson(docEvent, evtPayload);
  client.publish(topicEvent.c_str(), evtPayload.c_str());
  Serial.println("[MQTT TX] " + evtPayload);
  
  session.sessionId = ""; 
}

// ==========================================
// MQTT CALLBACK - PARSE JSON CHUẨN
// ==========================================
void callback(char* topic, byte* payload, unsigned int length) {
  String msg = ""; for (int i = 0; i < length; i++) msg += (char)payload[i];
  Serial.println("\n[MQTT RX] Nhận: " + msg);

  StaticJsonDocument<512> doc;
  DeserializationError error = deserializeJson(doc, msg);
  
  if (error) {
    if (currentState == AUTH_SUCCESS && msg.indexOf('_') > 0) { sendRS485("FWD:" + msg); }
    return;
  }

  String targetMac = doc["targetMac"] | doc["hardwareId"] | myMAC; 
  if (targetMac != myMAC) {
    if (currentState == AUTH_SUCCESS) { sendRS485("FWD_JSON:" + msg); } 
    return;
  }

  String cmd = doc["cmd"] | "";
  String sessionId = doc["session_id"] | doc["sessionId"] | ""; 
  int socketIndex = doc["socketIndex"] | 1; 

  // 1. LỆNH BẮT ĐẦU SẠC
  if (cmd == "SESSION_START") {
    float limitKwh = doc["energyKwh"] | doc["energyLimitKwh"] | 0.0f;
    uint32_t limitSecs = doc["uptimeSecs"] | doc["timeLimitSecs"] | 0;

    Serial.printf(" -> Yêu cầu BẬT sạc: Socket=%d, Limit=%.2f Kwh, Secs=%lu\n", socketIndex, limitKwh, limitSecs);

    if (socketIndex == 1) {
      if(sendChargeToI2C(I2C_ADDR_1, limitKwh, limitSecs)) { 
        isChargingID1 = true; 
        session1.sessionId = sessionId; session1.limitKwh = limitKwh; session1.limitSecs = limitSecs; session1.lastTelemetryTime = millis();
        
        StaticJsonDocument<128> ev; ev["event"] = "SESSION_STARTED"; ev["sessionId"] = sessionId; ev["status"] = "SUCCESS";
        String evStr; serializeJson(ev, evStr); client.publish(topicEvent.c_str(), evStr.c_str());
        
        playAudio("/1.wav"); // PHÁT ÂM THANH: KÍCH HOẠT GÓI SẠC
      }
    } 
    else if (socketIndex == 2) {
      if(sendChargeToI2C(I2C_ADDR_2, limitKwh, limitSecs)) { 
        isChargingID2 = true; 
        session2.sessionId = sessionId; session2.limitKwh = limitKwh; session2.limitSecs = limitSecs; session2.lastTelemetryTime = millis();
        
        StaticJsonDocument<128> ev; ev["event"] = "SESSION_STARTED"; ev["sessionId"] = sessionId; ev["status"] = "SUCCESS";
        String evStr; serializeJson(ev, evStr); client.publish(topicEvent.c_str(), evStr.c_str());
        
        playAudio("/1.wav"); // PHÁT ÂM THANH: KÍCH HOẠT GÓI SẠC
      }
    }
  } 
  
  // 2. LỆNH NGẮT SẠC TỪ APP (NGƯỜI DÙNG HỦY)
  else if (cmd == "SESSION_STOPPED" || cmd == "SESSION_STOP") {
    Serial.println(" -> Người dùng ấn HỦY sạc!");
    if (socketIndex == 1 && isChargingID1) {
      sendChargeToI2C(I2C_ADDR_1, 0, 0); 
      readFinalAndSendStop(1, I2C_ADDR_1, session1, "USER_CANCELLED");
      isChargingID1 = false;
      playAudio("/2.wav"); // PHÁT ÂM THANH: NGƯỜI DÙNG CHỦ ĐỘNG NGẮT
    } else if (socketIndex == 2 && isChargingID2) {
      sendChargeToI2C(I2C_ADDR_2, 0, 0); 
      readFinalAndSendStop(2, I2C_ADDR_2, session2, "USER_CANCELLED");
      isChargingID2 = false;
      playAudio("/2.wav"); // PHÁT ÂM THANH: NGƯỜI DÙNG CHỦ ĐỘNG NGẮT
    }
  }
}

// Hàm gom xử lý đọc Data & Báo Telemetry
void processLocalSocket(int socketIndex, bool &isChargingFlag, uint8_t i2cAddr, SessionData &session) {
  if (!isChargingFlag) return;
  
  float v, a, p, remWh; uint32_t remS;
  
  if (readI2CSafe(i2cAddr, v, a, p, remWh, remS)) {
    float usedKwh = 0.0f;
    if (session.limitKwh > 0.001f) usedKwh = session.limitKwh - (remWh / 1000.0f);
    else usedKwh = (9999999.0f - remWh) / 1000.0f;
    if (usedKwh < 0) usedKwh = 0;

    uint32_t usedSecs = 0;
    if (session.limitSecs > 0) usedSecs = session.limitSecs - remS;
    else usedSecs = 99999999 - remS;

    // 1. KIỂM TRA ĐIỀU KIỆN DỪNG TỰ ĐỘNG (HẾT GÓI SẠC)
    if (remWh <= 0.01f || remS == 0) {
      Serial.printf(" -> [SOCKET %d] Đã đạt giới hạn. NGẮT!\n", socketIndex);
      isChargingFlag = false;
      String reason = (remS == 0) ? "TIME_LIMIT_REACHED" : "ENERGY_LIMIT_REACHED";
      readFinalAndSendStop(socketIndex, i2cAddr, session, reason);
      
      playAudio("/3.wav"); // PHÁT ÂM THANH: HẾT GÓI SẠC
    } 
    // 2. GỬI TELEMETRY ĐỊNH KỲ MỖI 5 GIÂY
    else if (millis() - session.lastTelemetryTime >= 5000) {
      session.lastTelemetryTime = millis();
      
      StaticJsonDocument<256> doc;
      doc["hardwareId"] = myMAC;
      doc["socketIndex"] = socketIndex;
      doc["sessionId"] = session.sessionId;
      
      String eStr = String(usedKwh, 4);
      String vStr = String(v, 2);
      String aStr = String(a, 2);

      doc["energyKwh"] = serialized(eStr); 
      doc["uptimeSecs"] = usedSecs;
      doc["voltage"] = serialized(vStr);        
      doc["ampe"] = serialized(aStr);        
      
      String payload; serializeJson(doc, payload);
      client.publish(topicTelemetry.c_str(), payload.c_str());
      Serial.println("[TELEMETRY] " + payload);
    }
  }
}

void setup() {
  // CRITICAL: Dùng SERIAL_TX_ONLY để giải phóng hoàn toàn chân RX (GPIO3) cho âm thanh I2S
  Serial.begin(115200, SERIAL_8N1, SERIAL_TX_ONLY); 
  rs485.begin(9600); 
  rs485.setTimeout(50); 

  Wire.begin(); 
  pinMode(DE_RE_PIN, OUTPUT); digitalWrite(DE_RE_PIN, LOW);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(OPTO_PIN, OUTPUT); digitalWrite(OPTO_PIN, LOW); 
  
  Serial.println("\n--- KHỞI ĐỘNG MASTER NODE ---");

  // KHỞI TẠO Ổ CỨNG FLASH & ÂM THANH
  if (!LittleFS.begin()) {
    Serial.println("[LỖI] Không thể mở LittleFS! Tính năng Audio sẽ bị tắt.");
  } else {
    out = new AudioOutputI2SNoDAC();
    out->SetGain(0.8); // Mức âm lượng 80%
    wav = new AudioGeneratorWAV(); 
  }

  // === KIỂM TRA DOUBLE RESET TỪ BỘ NHỚ RTC ===
  ESP.rtcUserMemoryRead(0, &rtcData, sizeof(rtcData));
  if (rtcData == DRD_MAGIC_NUMBER) {
    Serial.println("[SYSTEM] Phát hiện Double Reset! Tiến hành xóa WiFi...");
    isDoubleReset = true;
    
    rtcData = 0; 
    ESP.rtcUserMemoryWrite(0, &rtcData, sizeof(rtcData));
    
    WiFiManager wm;
    wm.resetSettings(); 
  } else {
    rtcData = DRD_MAGIC_NUMBER;
    ESP.rtcUserMemoryWrite(0, &rtcData, sizeof(rtcData));
    Serial.println("[SYSTEM] Khởi động bình thường...");
  }
  // ==========================================

  myMAC = WiFi.macAddress(); 
  myMAC.replace(":", "");
  String apName = "NTech_Smart_" + myMAC; 

  WiFiManager wm;
  
  // CSS Giao Diện
  String customCSS = R"EOF(
  <style>
    body { background: linear-gradient(135deg, #667eea 0%, #764ba2 100%); color: #333; font-family: system-ui, sans-serif; margin: 0; display: flex; justify-content: center; align-items: center; min-height: 100vh; }
    .wrap { background: rgba(255, 255, 255, 0.95); padding: 40px 30px; border-radius: 20px; box-shadow: 0 20px 40px rgba(0,0,0,0.2); max-width: 400px; width: 90%; text-align: center; }
    h1 { color: #1a202c; font-size: 26px; font-weight: 800; margin-bottom: 25px; }
    button { background: #4299e1; color: white; border: none; border-radius: 12px; padding: 14px 20px; font-size: 16px; font-weight: 600; width: 100%; cursor: pointer; transition: all 0.3s; margin-bottom: 12px; }
    button:hover { background: #3182ce; transform: translateY(-2px); }
    input[type='text'], input[type='password'] { width: 100%; padding: 14px; margin: 10px 0 20px; border: 2px solid #e2e8f0; border-radius: 12px; box-sizing: border-box; font-size: 16px; background: #f7fafc; }
  </style>
  )EOF";
  
  wm.setCustomHeadElement(customCSS.c_str());
  if (!wm.autoConnect(apName.c_str(), "12345678")) {
    delay(3000); ESP.restart(); 
  }

  String prefix = "DEVICES/" + myMAC;
  topicStatus = prefix + "/status"; topicCmd = prefix + "/cmd"; topicTelemetry = prefix + "/telemetry";
  topicEvent = prefix + "/event"; topicHeartbeat = prefix + "/heartbeat/0";
  
  client.setServer(mqtt_server, mqtt_port); 
  client.setCallback(callback);
  client.setBufferSize(1024);
}

void loop() {
  // LIÊN TỤC BƠM DỮ LIỆU RA LOA KHI CÓ NHẠC
  if (wav != NULL && wav->isRunning()) {
    if (!wav->loop()) {
      wav->stop();
    }
  }

  // === XÓA CỜ DOUBLE RESET SAU 3 GIÂY ===
  if (!drdCleared && millis() > DRD_TIMEOUT) {
    rtcData = 0;
    ESP.rtcUserMemoryWrite(0, &rtcData, sizeof(rtcData));
    drdCleared = true;
  }

  // 1. DUY TRÌ MQTT & HEARTBEAT MỖI 5 GIÂY
  if (!client.connected()) {
    if (millis() - lastMqttReconnect > 5000) {
      lastMqttReconnect = millis(); 
      if (client.connect(("ESPMaster-" + myMAC).c_str(), mqtt_user, mqtt_pass)) {
        client.subscribe(topicCmd.c_str()); 
        StaticJsonDocument<128> bootMsg; bootMsg["event"] = "BOOT"; bootMsg["status"] = "AVAILABLE"; bootMsg["uptimeSecs"] = millis()/1000;
        String bootStr; serializeJson(bootMsg, bootStr); client.publish(topicHeartbeat.c_str(), bootStr.c_str());
        lastHeartbeatTime = millis() - 5000;
      }
    }
  } else {
    client.loop(); 
    
    // --- GỬI HEARTBEAT MỖI 5 GIÂY DÀNH CHO CÁC Ổ CHƯA SẠC ---
    if (millis() - lastHeartbeatTime >= 5000) {
        lastHeartbeatTime = millis();
        
        StaticJsonDocument<512> hb; 
        hb["event"] = "HEARTBEAT"; 
        hb["hardwareId"] = myMAC;
        hb["status"] = "AVAILABLE"; 
        hb["uptimeSecs"] = millis() / 1000;

        JsonArray sockets = hb.createNestedArray("sockets");
        String v1Str, a1Str, p1Str, v2Str, a2Str, p2Str;

        // Chỉ đưa Ổ số 1 vào Heartbeat nếu NÓ KHÔNG SẠC
        if (!isChargingID1) {
            JsonObject s1 = sockets.createNestedObject();
            s1["socketIndex"] = 1;
            float v1 = 0, a1 = 0, p1 = 0, remWh1 = 0; uint32_t remS1 = 0;
            bool alive1 = readI2CSafe(I2C_ADDR_1, v1, a1, p1, remWh1, remS1);
            
            s1["alive"] = alive1; 
            s1["isCharging"] = false;
            
            if (alive1) {
                v1Str = String(v1, 2); a1Str = String(a1, 2); p1Str = String(p1, 2);
                s1["voltage"] = serialized(v1Str);
                s1["ampe"] = serialized(a1Str);
                s1["power"] = serialized(p1Str);
            }
        }

        // Chỉ đưa Ổ số 2 vào Heartbeat nếu NÓ KHÔNG SẠC
        if (!isChargingID2) {
            JsonObject s2 = sockets.createNestedObject();
            s2["socketIndex"] = 2;
            float v2 = 0, a2 = 0, p2 = 0, remWh2 = 0; uint32_t remS2 = 0;
            bool alive2 = readI2CSafe(I2C_ADDR_2, v2, a2, p2, remWh2, remS2);
            
            s2["alive"] = alive2; 
            s2["isCharging"] = false;
            
            if (alive2) {
                v2Str = String(v2, 2); a2Str = String(a2, 2); p2Str = String(p2, 2);
                s2["voltage"] = serialized(v2Str);
                s2["ampe"] = serialized(a2Str);
                s2["power"] = serialized(p2Str);
            }
        }

        // Đẩy Heartbeat lên Server. Nếu cả 2 đều sạc thì mảng sockets[] sẽ rỗng tinh!
        String hbStr; 
        serializeJson(hb, hbStr); 
        client.publish(topicHeartbeat.c_str(), hbStr.c_str());
        Serial.println("[HEARTBEAT] " + hbStr);
    }
  }

  // 2. BỘ XÁC THỰC RS485
  bool currentBtn = digitalRead(BUTTON_PIN);
  if (currentState == IDLE && lastButtonState == HIGH && currentBtn == LOW) {
    delay(50); 
    if (digitalRead(BUTTON_PIN) == LOW) {
      digitalWrite(OPTO_PIN, HIGH); 
      currentChallengeStr = String(random(100000, 999999));
      expectedHash = generateMD5(currentChallengeStr + "_" + SECRET_KEY);
      currentState = AUTHENTICATING; authStartTime = millis(); lastSendTime = 0; 
    }
  }
  lastButtonState = currentBtn;

  if (currentState == AUTHENTICATING) {
    if (millis() - authStartTime >= AUTH_TIMEOUT) { 
      digitalWrite(OPTO_PIN, LOW); currentState = IDLE; 
    } 
    else if (millis() - lastSendTime >= SEND_INTERVAL) { 
      sendRS485("CHALLENGE:" + currentChallengeStr); lastSendTime = millis(); 
    }
    
    if (rs485.available()) {
      String msg = rs485.readStringUntil('\n'); msg.trim();
      int index = msg.indexOf("RESPONSE:");
      if (index != -1) {
        String receivedHash = msg.substring(index + 9); receivedHash.trim(); 
        if (receivedHash == expectedHash) { 
          currentState = AUTH_SUCCESS; 
        } else { 
          digitalWrite(OPTO_PIN, LOW); currentState = IDLE; 
        }
      }
    }
  }

  if (currentState == AUTH_SUCCESS && rs485.available()) {
    String msg = rs485.readStringUntil('\n'); msg.trim();
    if (msg.startsWith("DATA:")) {
      String payload = msg.substring(5); 
      int firstColon = payload.indexOf(':');
      if (firstColon > 0) {
        String slaveMAC = payload.substring(0, firstColon); String slaveData = payload.substring(firstColon + 1);
        String slaveTopic = "DEVICES/" + slaveMAC + "/telemetry"; 
        client.publish(slaveTopic.c_str(), slaveData.c_str()); 
      }
    }
  }

  // 3. ĐỌC I2C NHANH (MỖI 2 GIÂY) - Kích hoạt Telemetry mỗi 5 giây
  if (millis() - lastI2CPoll >= 2000) {
    lastI2CPoll = millis();
    processLocalSocket(1, isChargingID1, I2C_ADDR_1, session1); 
    processLocalSocket(2, isChargingID2, I2C_ADDR_2, session2);
    if (currentState == AUTH_SUCCESS) { sendRS485("REQ_DATA"); } 
  }
}