#include <SoftwareSerial.h>
#include <MD5Builder.h>
#include <Wire.h>
#include <ESP8266WiFi.h> 
#include <ArduinoJson.h> 

#define RX_PIN D7
#define TX_PIN D6
#define DE_RE_PIN D8

#define I2C_ADDR_1 0x50 
#define I2C_ADDR_2 0x51 

const String SECRET_KEY = "MY_SMART_SOCKET_KEY_2026"; 
SoftwareSerial rs485(RX_PIN, TX_PIN);
String myMAC = "";

bool isAuthenticated = false;
bool isChargingID1 = false, isChargingID2 = false;

struct SessionData {
  float limitKwh = 0.0;
  uint32_t limitSecs = 0;
};
SessionData session1, session2;

String generateMD5(String payload) {
  MD5Builder md5; md5.begin(); md5.add(payload); md5.calculate(); return md5.toString();
}

void sendRS485(String payload) {
  while(rs485.available()) rs485.read(); // Clear rác trước khi gửi
  digitalWrite(DE_RE_PIN, HIGH); 
  delay(5); 
  rs485.println(); rs485.println(payload); 
  rs485.flush(); 
  delay(5);
  digitalWrite(DE_RE_PIN, LOW);  
}

bool readI2CSafe(uint8_t addr, float &v, float &a, float &p, float &remWh, uint32_t &remS) {
  if (Wire.requestFrom((uint8_t)addr, (uint8_t)20) != 20) return false;
  uint8_t rx[20]; bool allFF = true;
  for(int i=0; i<20; i++) {
    rx[i] = Wire.read(); if(rx[i] != 0xFF) allFF = false;
  }
  if(allFF) return false; 
  memcpy(&v, &rx[0], 4); memcpy(&a, &rx[4], 4); memcpy(&p, &rx[8], 4);
  memcpy(&remWh, &rx[12], 4); memcpy(&remS, &rx[16], 4);
  if(isnan(remWh) || remS > 100000000) return false; 
  return true;
}

bool sendChargeToI2C(uint8_t address, float kwh, uint32_t secs) {
  float wh_to_send = (kwh > 0.001f) ? (kwh * 1000.0f) : 9999999.0f; 
  uint32_t secs_to_send = (secs > 0) ? secs : 99999999;             
  if (kwh <= 0.001f && secs == 0) { wh_to_send = 0.0f; secs_to_send = 0; }

  Wire.beginTransmission(address);
  Wire.write((uint8_t*)&wh_to_send, 4); Wire.write((uint8_t*)&secs_to_send, 4);
  bool success = (Wire.endTransmission() == 0);
  return success;
}

void setup() {
  Serial.begin(115200); 
  rs485.begin(9600); 
  rs485.setTimeout(150);
  Wire.begin(); 
  pinMode(DE_RE_PIN, OUTPUT); digitalWrite(DE_RE_PIN, LOW); 
  
  WiFi.mode(WIFI_OFF);
  myMAC = WiFi.macAddress(); myMAC.replace(":", "");
  
  Serial.println("\n--- SLAVE KHỞI ĐỘNG --- MAC: " + myMAC);
}

void reportSocket(int socketIndex, bool &isChargingFlag, uint8_t i2cAddr, SessionData &session) {
  if (!isChargingFlag) return;
  float v, a, p, remWh; uint32_t remS;
  if (readI2CSafe(i2cAddr, v, a, p, remWh, remS)) {
    float usedKwh = 0.0f;
    if (session.limitKwh > 0.001f) usedKwh = session.limitKwh - (remWh / 1000.0f); else usedKwh = (9999999.0f - remWh) / 1000.0f;
    if (usedKwh < 0) usedKwh = 0;

    uint32_t usedSecs = 0;
    if (session.limitSecs > 0) usedSecs = session.limitSecs - remS; else usedSecs = 99999999 - remS;

    if (remWh <= 0.01f || remS == 0) {
      isChargingFlag = false;
      sendRS485("DATA:" + myMAC + ":{\"event\":\"SESSION_STOPPED\",\"socketIndex\":" + String(socketIndex) + "}");
    } else {
      StaticJsonDocument<256> doc; doc["hardwareId"] = "SLAVE_" + myMAC; doc["socketIndex"] = socketIndex;
      doc["energyKwh"] = usedKwh; doc["uptimeSecs"] = usedSecs;
      doc["voltage"] = v; doc["ampe"] = a;   
      String jsonStr; serializeJson(doc, jsonStr); sendRS485("DATA:" + myMAC + ":" + jsonStr);
    }
  }
}

void loop() {
  // LUÔN LUÔN LẮNG NGHE RS485, BẤT KỂ TRẠNG THÁI XÁC THỰC
  if (rs485.available()) {
    String msg = rs485.readStringUntil('\n'); msg.trim();
    if(msg.length() == 0) return; // Bỏ qua dòng trống

    // 1. NGHE CHALLENGE (XÁC THỰC)
    int challengeIndex = msg.indexOf("CHALLENGE:");
    if (challengeIndex != -1) {
      String challengeStr = msg.substring(challengeIndex + 10);
      String myHash = generateMD5(challengeStr + "_" + SECRET_KEY);
      
      delay(50); // CHỜ MASTER NHẢ CHÂN DE/RE XUỐNG MỨC LOW TRƯỚC KHI TRẢ LỜI
      sendRS485("RESPONSE:" + myHash);
      
      if (!isAuthenticated) {
         isAuthenticated = true; 
         Serial.println("[SLAVE OK] Xác thực thành công!");
      }
      return; // Xử lý xong gói tin này thì vòng lên nghe tiếp
    }

    // NẾU CHƯA XÁC THỰC MÀ NHẬN LỆNH KHÁC -> BỎ QUA
    if (!isAuthenticated) return;

    // 2. NGHE YÊU CẦU DỮ LIỆU TỪ MASTER
    if (msg.indexOf("REQ_DATA") != -1) {
      reportSocket(1, isChargingID1, I2C_ADDR_1, session1); delay(30); 
      reportSocket(2, isChargingID2, I2C_ADDR_2, session2);
      return;
    }
      
    // 3. MASTER CHUYỂN TIẾP LỆNH MQTT
    if (msg.startsWith("FWD_JSON:")) {
      String jsonPayload = msg.substring(9); 
      StaticJsonDocument<512> doc;
      DeserializationError error = deserializeJson(doc, jsonPayload);

      if (!error) {
        String targetMac = doc["targetMac"] | doc["hardwareId"] | "";
        if (targetMac == myMAC) {
          String cmd = doc["cmd"] | "";
          int socketIndex = doc["socketIndex"] | 1;
          float limitKwh = doc["energyKwh"] | doc["energyLimitKwh"] | 0.0f;
          uint32_t limitSecs = doc["uptimeSecs"] | doc["timeLimitSecs"] | 0;

          if (cmd == "SESSION_START") {
            if (socketIndex == 1) {
              session1.limitKwh = limitKwh; session1.limitSecs = limitSecs;
              if (sendChargeToI2C(I2C_ADDR_1, limitKwh, limitSecs)) { isChargingID1 = true; }
            } else if (socketIndex == 2) {
              session2.limitKwh = limitKwh; session2.limitSecs = limitSecs;
              if (sendChargeToI2C(I2C_ADDR_2, limitKwh, limitSecs)) { isChargingID2 = true; }
            }
          } 
          else if (cmd == "SESSION_STOPPED" || cmd == "SESSION_STOP") {
            if (socketIndex == 1 && isChargingID1) {
              sendChargeToI2C(I2C_ADDR_1, 0, 0); isChargingID1 = false;
              sendRS485("DATA:" + myMAC + ":{\"event\":\"SESSION_STOPPED\",\"socketIndex\":1,\"reason\":\"USER_CANCELLED\"}");
            } else if (socketIndex == 2 && isChargingID2) {
              sendChargeToI2C(I2C_ADDR_2, 0, 0); isChargingID2 = false;
              sendRS485("DATA:" + myMAC + ":{\"event\":\"SESSION_STOPPED\",\"socketIndex\":2,\"reason\":\"USER_CANCELLED\"}");
            }
          }
        } 
      }
    }
  }
}