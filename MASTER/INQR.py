import serial
import qrcode
import time
import re
import json

# --- CẤU HÌNH ---
COM_PORT = 'COM14'  # ĐỔI LẠI CỔNG CỦA BẠN
BAUD_RATE = 115200
# ----------------

def clean_filename(text):
    return re.sub(r'[^a-zA-Z0-9]', '', text)

def reset_esp(ser):
    print("-> [1/3] Đang gửi tín hiệu Reset...")
    ser.dtr = False
    ser.rts = False
    time.sleep(0.1)
    ser.dtr = True
    ser.rts = True
    # QUAN TRỌNG: Tăng thời gian chờ lên 5 giây để ESP khởi động xong hẳn
    print("-> [2/3] Đợi ESP khởi động (5s)...")
    time.sleep(5) 
    print("-> [3/3] ESP đã sẵn sàng!")

# Hàm mới: Chỉ hỏi xin địa chỉ MAC của ESP8266
def get_mac_from_esp(ser):
    # Xả rác cũ
    ser.reset_input_buffer()
    
    print("-> Gửi lệnh yêu cầu lấy MAC: GET_MAC ...")
    ser.write(b"GET_MAC\n")
    
    # Chờ 1 chút để ESP xử lý và gửi lại
    time.sleep(1.5)
    
    if ser.in_waiting > 0:
        try:
            # Đọc toàn bộ dữ liệu trong buffer
            raw_data = ser.read(ser.in_waiting).decode('utf-8', errors='ignore')
            
            # Dùng Regex để tìm chuỗi JSON
            match = re.search(r'\{.*\}', raw_data)
            
            if match:
                data = json.loads(match.group(0))
                return data.get("mac") # Trả về thẳng chuỗi MAC
            else:
                print(f"   (Data nhận được không phải JSON: {raw_data.strip()})")
        except Exception as e:
            print(f"Lỗi đọc data: {e}")
            
    return None

# Hàm mới: Tạo QR dựa trên MAC và ID truyền vào
def create_qr_file(mac_address, socket_id):
    try:
        # Gom MAC và ID lại thành 1 chuỗi JSON chuẩn
        qr_data = json.dumps({"mac": mac_address, "id": socket_id})
        filename = f"{clean_filename(mac_address)}_{socket_id}.png"
        
        qr = qrcode.QRCode(box_size=10, border=4)
        qr.add_data(qr_data) # Bơm data vào QR
        qr.make(fit=True)
        img = qr.make_image(fill_color="black", back_color="white")
        img.save(filename)
        print(f"-> [THÀNH CÔNG] Đã lưu ảnh: {filename}")
        return True
    except Exception as e:
        print(f"-> Lỗi tạo ảnh: {e}")
        return False

def main():
    try:
        ser = serial.Serial(COM_PORT, BAUD_RATE, timeout=2)
        print(f"--- KẾT NỐI {COM_PORT} THÀNH CÔNG ---")
        
        # 1. Reset ESP
        reset_esp(ser)
        
        # 2. Gửi lệnh lấy MAC Address
        mac_addr = None
        for i in range(3):
            mac_addr = get_mac_from_esp(ser)
            if mac_addr: break
            print(f"   (Thử lại lần {i+1}...)")

        # 3. Nếu lấy MAC thành công -> Đẻ ra 2 file ảnh
        if mac_addr:
            print(f"-> Đã lấy được MAC gốc của bo mạch: {mac_addr}")
            print("-" * 20)
            create_qr_file(mac_addr, "ID1")
            create_qr_file(mac_addr, "ID2")
        else:
            print("-> THẤT BẠI: Không lấy được MAC từ ESP8266.")

        ser.close()
        print("\n=== KẾT THÚC ===")

    except Exception as e:
        print(f"LỖI: Không thể mở cổng {COM_PORT}. Nhớ tắt Arduino IDE!")

if __name__ == "__main__":
    main()