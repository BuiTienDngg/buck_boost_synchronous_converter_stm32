# Buck Boost | BB_case v1

Kích thước thân 100 × 108 × 54 mm. Nút nhô thêm 1,1 mm. STEP dùng hệ tọa độ Assembly 1. Khi lắp, thay mặt V3 bằng mặt mới, không chồng hai mặt. Tab BB_case là STEP nhập. Mã dựng lại dùng CadQuery 2.5.2, cadquery-ocp 7.7.2, chạy makecase.py trong thư mục riêng.

## In và lắp thử
- Đơn vị mm. In Front và Back mỗi loại 1, Spacer 4, Button 5. Các file STL đã xoay về mặt bàn in. Kiểm tra cầu ngang và hỗ trợ cho hốc cổng, nút, ô cửa sổ.
- Lắp 5 nút từ trong mặt trước, đầu nhỏ hướng ra ngoài. Đặt controller lên 4 trụ cao 6 mm. Chú ý vị trí USB-C, núm xoay, hàng chân và đèn. Đặt ống đệm rồi lắp PCB3, hướng KF7.62 về khe cạnh. Kiểm tra chiều lắp các cọc và đai ốc trước khi siết.
- Tâm 4 lỗ cách nhau 70,459 × 93,827 mm. Khoảng cách giữa mặt phẳng giữa hai PCB trong Assembly 1 là 15,41148 mm. Chiều dài đệm tính bằng khoảng cách này trừ nửa tổng độ dày thật của hai bo. Đệm kèm theo dài 14,588 mm theo STEP 0,823 mm. Nếu hai bo đều dày 1,6 mm, kiểm tra lại khoảng cách thực khi cắm header trước khi thay đệm.
- Vít dự kiến cho bo là 4 vít M3 × 22 mm từ sau PCB3 xuyên cả hai bo và đệm vào trụ. Cho nắp dùng 4 vít M3 × 40 mm đầu trụ đường kính dưới 6,5 mm. Lỗ mồi 2,6 mm cần thử tarô M3 trên mẫu in. Kiểm tra chiều sâu, không siết ép PCB. 
- Cửa sổ 44 × 64 mm theo Sketch 5 của mặt V3. Chưa có mô hình màn hình trong Assembly để kiểm tra. Thử độ vừa với màn hình, đầu cắm USB thực tế, nút và cọc trước khi in toàn bộ. Kiểm tra kích thước dây, đầu siết và phần đầu jack chìm.
- Khe thông gió thụ động hai cạnh và lưng. Chưa thử nhiệt dưới tải, cách điện, khả năng chống chạm hay độ bền cơ khí. Bản mẫu dùng kiểm tra lắp ráp.
