#include <Arduino.h>
#include <LittleFS.h>
#include "AudioGeneratorWAV.h"      
#include "AudioOutputI2SNoDAC.h"
#include "AudioFileSourceLittleFS.h"

AudioGeneratorWAV *wav;             
AudioFileSourceLittleFS *file = NULL; 
AudioOutputI2SNoDAC *out;

// --- CẤU HÌNH DANH SÁCH BÀI HÁT ---
int currentTrack = 1;       // Bắt đầu từ bài số 1
const int totalTracks = 3;  // Tổng số bài hát bạn có (1.wav, 2.wav, 3.wav)

// Hàm phát âm thanh (Nhận đầu vào là kiểu String cho dễ ghép tên)
void playAudio(String filename) {
  if (wav->isRunning()) {
    wav->stop();
  }
  
  // Xóa bộ nhớ file cũ
  if (file != NULL) {
    delete file;
    file = NULL;
  }

  // Mở file mới
  file = new AudioFileSourceLittleFS(filename.c_str());
  
  if (file->isOpen()) {
    Serial.println("-> Đang phát: " + filename);
    wav->begin(file, out);
  } else {
    Serial.println("-> [LỖI] Không tìm thấy file: " + filename);
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n--- CHẾ ĐỘ PHÁT LẶP LẠI LIÊN TỤC ---");

  if (!LittleFS.begin()) {
    Serial.println("LỖI: Không thể mở LittleFS!");
    return;
  }

  out = new AudioOutputI2SNoDAC();
  out->SetGain(0.5); // Âm lượng 50%
  
  wav = new AudioGeneratorWAV(); 

  // Bắt đầu phát bài đầu tiên khi cấp nguồn
  String firstFile = "/" + String(currentTrack) + ".wav";
  playAudio(firstFile); 
}

void loop() {
  // Liên tục bơm dữ liệu ra loa
  if (wav->isRunning()) {
    // Nếu wav->loop() trả về false nghĩa là bài hát ĐÃ CHẠY XONG
    if (!wav->loop()) {
      wav->stop();
      Serial.printf("Đã phát xong bài %d. Chuyển bài tiếp theo...\n", currentTrack);
      
      // Nghỉ 1 giây giữa các bài cho đỡ dồn dập
      delay(1000); 

      // Tăng số thứ tự bài lên
      currentTrack++;
      
      // Nếu vượt quá tổng số bài thì quay lại bài 1
      if (currentTrack > totalTracks) {
        currentTrack = 1;
        Serial.println("--- BẮT ĐẦU LẠI VÒNG LẶP ---");
      }

      // Ghép số thứ tự thành tên file mới (VD: /2.wav) và phát
      String nextFile = "/" + String(currentTrack) + ".wav";
      playAudio(nextFile);
    }
  }
}