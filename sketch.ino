#include <Arduino.h>
#include <SPI.h>
#include <MFRC522.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <DHT.h>
#include "secrets.h"

struct CardOwner { const char* uid; const char* name; };
CardOwner owners[] = {
  {"10:10:80:A2", "Ilham"},
  {"11:22:33:44", "Kartu Tamu"},
  {"76:18:BB:79", "UID"}
};

const byte SECRET_TOKEN[16] = CARD_TOKEN;

#define RFID_SS_PIN 5
#define RFID_RST_PIN 27
#define RFID_SCK_PIN 18
#define RFID_MISO_PIN 19
#define RFID_MOSI_PIN 23
#define LCD_SDA_PIN 21
#define LCD_SCL_PIN 22
#define LCD_ADDR 0x27
#define SERVO_PIN 13
#define BUZZER_PIN 25
#define LED_RED_PIN 26
#define LED_GREEN_PIN 14
#define RELAY_PIN 32
#define RELAY_ACTIVE_LOW true
#define DHT_PIN 15
#define DHT_TYPE DHT22

DHT dht(DHT_PIN,DHT_TYPE);
#define DHT_INTERVAL_MS 2000
unsigned long lastDhtRead=0;
float temperature=NAN,humidity=NAN;

// ===== REVISI: batas status suhu ruangan (ubah sesuai kebutuhan) =====
#define TEMP_COLD_C 22.0    // di bawah ini  -> DINGIN
#define TEMP_HOT_C  30.0    // di atas ini   -> PANAS (selain itu NORMAL)

#define DATA_BLOCK 4
#define TRAILER_BLOCK 7
#define SERVO_CLOSED 0
#define SERVO_OPEN 90
#define SERVO_HOLD_MS 3000
#define MODE_TIMEOUT_MS 15000
#define PRESENCE_POLL_MS 200
#define GRACE_MS 2000
#define TELEMETRY_MS 5000
#define LCD_REFRESH_MS 1000
#define USAGE_TICK_MS 5000  // REVISI: interval pencatatan durasi terpakai/kosong

MFRC522 mfrc522(RFID_SS_PIN,RFID_RST_PIN);
MFRC522::MIFARE_Key keyA;
LiquidCrystal_I2C lcd(LCD_ADDR,16,2);
Servo doorServo;
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

enum Mode { MODE_ACCESS,MODE_REGISTER,MODE_DELETE };
enum Room { ROOM_EMPTY,ROOM_ACTIVE };
Mode mode=MODE_ACCESS;
Room room=ROOM_EMPTY;

unsigned long modeDeadline=0;
String sessionUid="";
unsigned long sessionStart=0,lastSeen=0,lastPoll=0;
unsigned long lastTele=0,lastLcd=0,lcdHoldUntil=0,servoCloseAt=0;
unsigned long lastWifiTry=0,lastMqttTry=0;
bool servoIsOpen=false;

// REVISI: penghitung durasi ruangan terpakai vs kosong
unsigned long lastUsageTick=0,usageRemainderMs=0;
unsigned long usedTotalS=0,idleTotalS=0;

void lcdRow(uint8_t row,const String& text){
  String t=text;
  while(t.length()<16)t+=' ';
  lcd.setCursor(0,row);
  lcd.print(t.substring(0,16));
}

void showMsg(const String& l1,const String& l2=""){
  lcdRow(0,l1);
  lcdRow(1,l2);
}

void showIdle(){
  showMsg("Tempelkan kartu",WiFi.status()==WL_CONNECTED?"WiFi: Online":"WiFi: Offline");
}

void relaySet(bool on){
  bool level=RELAY_ACTIVE_LOW?!on:on;
  digitalWrite(RELAY_PIN,level?HIGH:LOW);
  Serial.printf("[RELAY] %s | GPIO %d = %s\n",on?"ON":"OFF",RELAY_PIN,level?"HIGH":"LOW");
}

void toneBlocking(int freq,int ms){
  unsigned long half=500000UL/freq,end=millis()+ms;
  while(millis()<end){
    digitalWrite(BUZZER_PIN,HIGH);
    delayMicroseconds(half);
    digitalWrite(BUZZER_PIN,LOW);
    delayMicroseconds(half);
  }
}

void beep(int times,int onMs,int offMs,int freq=2000){
  for(int i=0;i<times;i++){
    toneBlocking(freq,onMs);
    if(i<times-1)delay(offMs);
  }
}

const char* ownerName(const String& uid){
  for(auto &o:owners)if(uid==o.uid)return o.name;
  return "Tidak dikenal";
}

bool isAuthorized(const String& uid){
  for(auto &o:owners)if(uid==o.uid)return true;
  return false;
}

unsigned long activeSeconds(){
  return room==ROOM_ACTIVE?(millis()-sessionStart)/1000:0;
}

void publishRoomState(){
  char payload[80];
  snprintf(payload,sizeof(payload),"{\"room_state\":%d,\"active_s\":%lu}",room==ROOM_ACTIVE?1:0,activeSeconds());
  mqtt.publish("v1/devices/me/telemetry",payload);
}

// REVISI: catat selisih waktu sejak pencatatan terakhir ke status ruangan saat ini
// used_s / idle_s  = tambahan detik (dijumlahkan ThingsBoard dengan aggregation SUM)
// used_total_s / idle_total_s = akumulasi sejak ESP32 menyala (nilai terakhir)
void flushUsage(){
  unsigned long now=millis();
  usageRemainderMs+=now-lastUsageTick;
  lastUsageTick=now;
  unsigned long s=usageRemainderMs/1000;
  if(s==0)return;
  usageRemainderMs-=s*1000;
  bool active=(room==ROOM_ACTIVE);
  if(active)usedTotalS+=s;else idleTotalS+=s;
  if(!mqtt.connected())return;
  char payload[140];
  snprintf(payload,sizeof(payload),
    "{\"used_s\":%lu,\"idle_s\":%lu,\"used_total_s\":%lu,\"idle_total_s\":%lu}",
    active?s:0UL,active?0UL:s,usedTotalS,idleTotalS);
  mqtt.publish("v1/devices/me/telemetry",payload);
}

void maintainConnection(){
  unsigned long now=millis();
  if(WiFi.status()!=WL_CONNECTED){
    if(now-lastWifiTry>10000){
      lastWifiTry=now;
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID,WIFI_PASS);
    }
    return;
  }
  if(!mqtt.connected()){
    if(now-lastMqttTry>5000){
      lastMqttTry=now;
      if(mqtt.connect("esp32-smartroom",TB_TOKEN,NULL)){
        Serial.println("[MQTT] Terhubung ke ThingsBoard");
        publishRoomState();
      }else Serial.printf("[MQTT] Gagal, rc=%d\n",mqtt.state());
    }
  }else mqtt.loop();
}

void publishEvent(const char* status,const String& uid,unsigned long sessionS){
  if(!mqtt.connected()){
    Serial.printf("[MQTT] Offline, event %s tidak terkirim\n",status);
    return;
  }
  int granted=strcmp(status,"GRANTED_IN")==0?1:0;
  char payload[260];
  snprintf(payload,sizeof(payload),
    "{\"status\":\"%s\",\"uid\":\"%s\",\"owner\":\"%s\",\"access_granted\":%d,\"room_state\":%d,\"session_s\":%lu,\"active_s\":%lu}",
    status,uid.c_str(),ownerName(uid),granted,room==ROOM_ACTIVE?1:0,sessionS,activeSeconds());
  mqtt.publish("v1/devices/me/telemetry",payload);
  Serial.printf("[MQTT] %s\n",payload);
}

void publishActiveTelemetry(){
  if(room!=ROOM_ACTIVE)return;
  unsigned long now=millis();
  if(now-lastTele<TELEMETRY_MS)return;
  lastTele=now;
  if(mqtt.connected())publishRoomState();
}

// REVISI: status suhu ruangan
const char* tempStatus(float t){
  if(t<TEMP_COLD_C)return "DINGIN";
  if(t>TEMP_HOT_C)return "PANAS";
  return "NORMAL";
}

void publishDhtTelemetry(){
  unsigned long now=millis();
  if(now-lastDhtRead<DHT_INTERVAL_MS)return;
  lastDhtRead=now;
  float h=dht.readHumidity(),t=dht.readTemperature();
  if(isnan(h)||isnan(t)){
    Serial.println("[DHT22] Gagal membaca sensor!");
    return;
  }
  temperature=t;
  humidity=h;
  Serial.printf("[DHT22] Suhu: %.2f C | Kelembapan: %.2f %% | Status: %s\n",temperature,humidity,tempStatus(temperature));
  if(mqtt.connected()){
    char payload[140];
    snprintf(payload,sizeof(payload),
      "{\"temperature\":%.2f,\"humidity\":%.2f,\"temp_status\":\"%s\"}",
      temperature,humidity,tempStatus(temperature));
    mqtt.publish("v1/devices/me/telemetry",payload);
    Serial.printf("[MQTT DHT22] %s\n",payload);
  }
}

String uidToString(const MFRC522::Uid& uid){
  String s="";
  for(byte i=0;i<uid.size;i++){
    if(uid.uidByte[i]<0x10)s+="0";
    s+=String(uid.uidByte[i],HEX);
    if(i<uid.size-1)s+=":";
  }
  s.toUpperCase();
  return s;
}

bool isMifareClassic(){
  MFRC522::PICC_Type t=mfrc522.PICC_GetType(mfrc522.uid.sak);
  return t==MFRC522::PICC_TYPE_MIFARE_MINI||
         t==MFRC522::PICC_TYPE_MIFARE_1K||
         t==MFRC522::PICC_TYPE_MIFARE_4K;
}

bool authenticate(){
  MFRC522::StatusCode st=(MFRC522::StatusCode)mfrc522.PCD_Authenticate(
    MFRC522::PICC_CMD_MF_AUTH_KEY_A,TRAILER_BLOCK,&keyA,&(mfrc522.uid));
  return st==MFRC522::STATUS_OK;
}

bool writeBlock(const byte* data16){
  if(!authenticate())return false;
  MFRC522::StatusCode st=(MFRC522::StatusCode)mfrc522.MIFARE_Write(DATA_BLOCK,(byte*)data16,16);
  return st==MFRC522::STATUS_OK;
}

bool tokenMatches(){
  if(!isMifareClassic()||!authenticate())return false;
  byte buf[18],size=sizeof(buf);
  MFRC522::StatusCode st=(MFRC522::StatusCode)mfrc522.MIFARE_Read(DATA_BLOCK,buf,&size);
  if(st!=MFRC522::STATUS_OK)return false;
  return memcmp(buf,SECRET_TOKEN,16)==0;
}

bool cardStillPresent(){
  byte atqa[2],size=sizeof(atqa);
  MFRC522::StatusCode r=mfrc522.PICC_WakeupA(atqa,&size);
  bool present=r==MFRC522::STATUS_OK||r==MFRC522::STATUS_COLLISION;
  if(present){
    if(mfrc522.PICC_ReadCardSerial()){
      if(uidToString(mfrc522.uid)!=sessionUid)present=false;
    }
    mfrc522.PICC_HaltA();
  }
  return present;
}

void startSession(const String& uid){
  flushUsage();                       // REVISI: tutup hitungan "kosong" sebelum status berubah
  room=ROOM_ACTIVE;
  sessionUid=uid;
  sessionStart=lastSeen=lastTele=millis();
  relaySet(true);
  digitalWrite(LED_GREEN_PIN,HIGH);
  Serial.println("[KAMAR] AKTIF: "+uid+" ("+ownerName(uid)+")");
  showMsg("Akses berhasil","Selamat datang");
  lcdHoldUntil=millis()+2000;
  beep(1,120,0,2500);
  doorServo.write(SERVO_OPEN);
  servoIsOpen=true;
  servoCloseAt=millis()+SERVO_HOLD_MS;
  publishEvent("GRANTED_IN",uid,0);
}

void endSession(){
  flushUsage();                       // REVISI: tutup hitungan "terpakai" sebelum status berubah
  unsigned long dur=(millis()-sessionStart)/1000;
  Serial.println("[KAMAR] Mengakhiri sesi...");
  relaySet(false);
  digitalWrite(LED_GREEN_PIN,LOW);
  room=ROOM_EMPTY;
  Serial.printf("[KAMAR] KOSONG. Durasi sesi: %lu detik\n",dur);
  publishEvent("GRANTED_OUT",sessionUid,dur);
  char l2[20];
  snprintf(l2,sizeof(l2),"Durasi %lu:%02lu",dur/60,dur%60);
  showMsg("Listrik OFF",l2);
  beep(1,300,0,1200);
  delay(1500);
  showIdle();
}

void updateServo(){
  if(servoIsOpen&&millis()>=servoCloseAt){
    doorServo.write(SERVO_CLOSED);
    servoIsOpen=false;
  }
}

void updateLcd(){
  if(room!=ROOM_ACTIVE)return;
  unsigned long now=millis();
  if(now<lcdHoldUntil||now-lastLcd<LCD_REFRESH_MS)return;
  lastLcd=now;
  unsigned long s=activeSeconds();
  char l2[20];
  snprintf(l2,sizeof(l2),"Durasi %02lu:%02lu",s/60,s%60);
  showMsg("Kamar: AKTIF",l2);
}

void accessDenied(const String& uid){
  Serial.println("[AKSES] DITOLAK "+uid);
  showMsg("Akses tidak","dikenali");
  digitalWrite(LED_RED_PIN,HIGH);
  publishEvent("DENIED",uid,0);
  beep(3,250,150,800);
  delay(1500);
  digitalWrite(LED_RED_PIN,LOW);
}

void handleRegister(const String& uid){
  if(!isMifareClassic()){
    Serial.println("[DAFTAR] Kartu bukan MIFARE Classic");
    showMsg("Kartu tidak","didukung");
    beep(2,100,100,800);
    delay(1500);
    return;
  }
  if(writeBlock(SECRET_TOKEN)){
    Serial.println("[DAFTAR] Berhasil "+uid);
    showMsg("Kartu terdaftar",uid.substring(0,16));
    beep(2,100,100,2500);
    publishEvent("REGISTERED",uid,0);
  }else{
    Serial.println("[DAFTAR] Gagal "+uid);
    showMsg("Daftar gagal","Coba lagi");
    beep(3,100,100,800);
  }
  delay(2000);
}

void handleDelete(const String& uid){
  byte zero[16]={0};
  if(isMifareClassic()&&writeBlock(zero)){
    Serial.println("[HAPUS] Berhasil "+uid);
    showMsg("Kartu dihapus",uid.substring(0,16));
    beep(1,300,0,1200);
    publishEvent("UNREGISTERED",uid,0);
  }else{
    Serial.println("[HAPUS] Gagal "+uid);
    showMsg("Hapus gagal","Coba lagi");
    beep(3,100,100,800);
  }
  delay(2000);
}

void handleSerial(){
  while(Serial.available()){
    char c=toupper(Serial.read());
    if(c!='R'&&c!='D')continue;
    if(room==ROOM_ACTIVE){
      Serial.println("[MODE] Ditolak: kamar sedang aktif, angkat kartu dulu");
      continue;
    }
    if(c=='R'){
      mode=MODE_REGISTER;
      showMsg("MODE DAFTAR","Tempel kartu...");
      Serial.println("[MODE] Daftar kartu aktif 15 detik, tempelkan kartu sekarang");
    }else{
      mode=MODE_DELETE;
      showMsg("MODE HAPUS","Tempel kartu...");
      Serial.println("[MODE] Hapus kartu aktif 15 detik, tempelkan kartu sekarang");
    }
    modeDeadline=millis()+MODE_TIMEOUT_MS;
  }
}

void setup(){
  Serial.begin(115200);
  delay(300);
  dht.begin();
  Serial.println("[DHT22] Sensor berhasil diinisialisasi");
  pinMode(RELAY_PIN,OUTPUT);
  pinMode(BUZZER_PIN,OUTPUT);
  pinMode(LED_RED_PIN,OUTPUT);
  pinMode(LED_GREEN_PIN,OUTPUT);
  digitalWrite(BUZZER_PIN,LOW);
  relaySet(false);
  digitalWrite(LED_RED_PIN,LOW);
  digitalWrite(LED_GREEN_PIN,LOW);

  Wire.begin(LCD_SDA_PIN,LCD_SCL_PIN);
  lcd.init();
  lcd.backlight();
  showMsg("Smart Door Lock","Memulai...");

  doorServo.setPeriodHertz(50);
  doorServo.attach(SERVO_PIN,500,2400);
  doorServo.write(SERVO_CLOSED);

  SPI.begin(RFID_SCK_PIN,RFID_MISO_PIN,RFID_MOSI_PIN,RFID_SS_PIN);
  mfrc522.PCD_Init();
  delay(50);
  mfrc522.PCD_SetAntennaGain(mfrc522.RxGain_max);
  mfrc522.PCD_DumpVersionToSerial();
  for(byte i=0;i<6;i++)keyA.keyByte[i]=0xFF;

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID,WIFI_PASS);
  unsigned long t0=millis();
  while(WiFi.status()!=WL_CONNECTED&&millis()-t0<10000)delay(300);

  mqtt.setServer(TB_SERVER,TB_PORT);
  mqtt.setBufferSize(512);
  lastUsageTick=millis();             // REVISI
  Serial.println("Siap. Kirim 'R' untuk daftar kartu, 'D' untuk hapus kartu.");
  showIdle();
}

void loop(){
  handleSerial();
  maintainConnection();
  publishActiveTelemetry();
  publishDhtTelemetry();
  if(millis()-lastUsageTick>=USAGE_TICK_MS)flushUsage();   // REVISI
  updateServo();
  updateLcd();

  if(mode!=MODE_ACCESS&&millis()>modeDeadline){
    mode=MODE_ACCESS;
    Serial.println("[MODE] Waktu habis, kembali ke mode akses");
    showIdle();
  }

  if(room==ROOM_ACTIVE){
    unsigned long now=millis();
    if(now-lastPoll>=PRESENCE_POLL_MS){
      lastPoll=now;
      if(cardStillPresent())lastSeen=now;
      else if(now-lastSeen>GRACE_MS){
        Serial.println("[RFID] Kartu tidak terdeteksi lagi");
        endSession();
      }
    }
    return;
  }

  if(!mfrc522.PICC_IsNewCardPresent()||!mfrc522.PICC_ReadCardSerial())return;

  String uid=uidToString(mfrc522.uid);
  Serial.println("[RFID] Kartu terdeteksi, UID: "+uid);

  switch(mode){
    case MODE_REGISTER:
      handleRegister(uid);
      mode=MODE_ACCESS;
      break;
    case MODE_DELETE:
      handleDelete(uid);
      mode=MODE_ACCESS;
      break;
    default:
      if(isAuthorized(uid)){
        mfrc522.PICC_HaltA();
        mfrc522.PCD_StopCrypto1();
        startSession(uid);
        return;
      }
      accessDenied(uid);
      break;
  }

  mfrc522.PICC_HaltA();
  mfrc522.PCD_StopCrypto1();
  delay(300);
  showIdle();
}
