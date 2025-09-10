#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_private/esp_clk.h"

void setup() { 
  
  Serial.begin(115200); 
  delay(1000);

}

void displayCpuFrequency() { 
    int cpu_freq = esp_clk_cpu_freq(); 
    Serial.print("CPU Frequency: "); 
    Serial.print(cpu_freq); 
    Serial.println(" Hz"); 
    }


void loop() {

  esp_chip_info_t chip_info; 
  esp_chip_info(&chip_info);

  Serial.println("ESP32 Chip Info:");
  Serial.printf("Chip model: %s\n", ESP.getChipModel()); 
  Serial.printf("Chip revision: %d\n", ESP.getChipRevision()); 
  Serial.printf("CPU cores: %d\n", chip_info.cores);
  displayCpuFrequency();
  Serial.printf("Features: %s%s\n", (chip_info.features & CHIP_FEATURE_WIFI_BGN) ? "WiFi " : "", (chip_info.features & CHIP_FEATURE_BLE) ? "BLE" : ""); 
  Serial.printf("Flash size: %d MB\n", ESP.getFlashChipSize() / (1024 * 1024));

  Serial.printf("\n");
  Serial.printf("Dummy Time delay \n");
  Serial.printf("\n");
  delay(5000);

}