/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// One-time owner-approved maintenance. No credentials, networking or pairing.
// Never writes the MBR, bootloader or partitions 1/2/4. Not the runtime sketch.
#include <Arduino.h>
#include <mbed.h>
#include <BlockDevice.h>
#include <MBRBlockDevice.h>
#include <LittleFileSystem.h>
#include <string.h>
#include <stdio.h>

static mbed::BlockDevice *root = nullptr;
static uint8_t initialMBR[512], block[1024];
static uint64_t userStart = 0, userSize = 0;
static uint32_t bootCRC = 0, wifiCRC = 0, userCRC = 0;
static bool ready = false, dumped = false, initialized = false;
static char line[96];
static size_t used = 0;
static bool overflow = false;
static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static uint32_t update(uint32_t crc, const uint8_t *p, size_t n) {
  while(n--) { crc^=*p++; for(unsigned b=0;b<8;b++) crc=(crc>>1)^(0xedb88320u&-(crc&1u)); }
  return crc;
}
static bool regionCRC(uint64_t start, uint64_t size, uint32_t &out) {
  uint32_t c=0xffffffffu;
  for(uint64_t done=0;done<size;) {
    size_t n=size-done>sizeof(block)?sizeof(block):(size_t)(size-done);
    if(root->read(block,start+done,n)!=0) return false;
    c=update(c,block,n);done+=n;
  }
  out=c^0xffffffffu;return true;
}
static uint32_t bootFingerprint() {
  return update(0xffffffffu,reinterpret_cast<const uint8_t *>(0x08000000u),0x40000u)^0xffffffffu;
}
static bool validateLayout() {
  uint8_t mbr[512];
  if(!root || root->read(mbr,0,sizeof(mbr))!=0 || mbr[510]!=0x55 || mbr[511]!=0xaa) return false;
  if(memcmp(mbr,initialMBR,sizeof(mbr))) return false;
  uint64_t erase=root->get_erase_size(userStart);
  if(!erase || userStart<erase || userStart%erase || userSize%erase || userSize!=131072u ||
      userStart>root->size() || userSize>root->size()-userStart) return false;
  for(unsigned i=0;i<4;i++) {
    if(i==2) continue;
    const uint8_t *e=mbr+446+i*16;
    uint64_t s=(uint64_t)le32(e+8)*512, n=(uint64_t)le32(e+12)*512;
    if(n && (s>root->size() || n>root->size()-s || (s<userStart+userSize && userStart<s+n))) return false;
  }
  return true;
}
static bool protectedUnchanged() {
  uint32_t current=0;
  uint64_t s=(uint64_t)le32(initialMBR+446+8)*512,n=(uint64_t)le32(initialMBR+446+12)*512;
  return bootFingerprint()==bootCRC && regionCRC(s,n,current) && current==wifiCRC && validateLayout();
}
static void status() {
  Serial.print("MG_GIGA MAINTENANCE ready=");Serial.print(ready?1:0);
  Serial.print(" user_bytes=");Serial.print((unsigned long)userSize);
  Serial.print(" bootloader_crc=");Serial.print(bootCRC);
  Serial.print(" wifi_partition_crc=");Serial.print(wifiCRC);
  Serial.print(" user_crc=");Serial.print(userCRC);
  Serial.print(" initialized=");Serial.println(initialized?1:0);
}
static void command() {
  if(overflow) {Serial.println("MG_GIGA ERROR maintenance_header");return;}
  if(!strcmp(line,"status")) {status();return;}
  if(!strcmp(line,"dump")) {
    if(!ready || initialized || !protectedUnchanged()) {Serial.println("MG_GIGA ERROR maintenance_guard");return;}
    Serial.print("MG_GIGA BACKUP BEGIN bytes=");Serial.print((unsigned long)userSize);
    Serial.print(" crc=");Serial.println(userCRC);
    for(uint64_t done=0;done<userSize;done+=sizeof(block)) {
      if(root->read(block,userStart+done,sizeof(block))!=0 || Serial.write(block,sizeof(block))!=sizeof(block)) {
        Serial.println("MG_GIGA ERROR backup_failed");return;
      }
    }
    dumped=true;
    Serial.println("\nMG_GIGA BACKUP END");return;
  }
  unsigned u=0,b=0,w=0;char extra=0;
  if(sscanf(line,"initialize %u %u %u %c",&u,&b,&w,&extra)!=3 || !ready || !dumped || initialized ||
     u!=userCRC || b!=bootCRC || w!=wifiCRC || !protectedUnchanged()) {
    Serial.println("MG_GIGA ERROR initialize_guard");return;
  }
  // MBRBlockDevice confines every erase/program to partition 3. No partition().
  mbed::MBRBlockDevice user(root,3);
  mbed::LittleFileSystem fs("giga");
  int rc=fs.reformat(&user);
  if(rc==0) rc=fs.unmount();
  bool protectedOK=protectedUnchanged();
  initialized=rc==0 && protectedOK;
  Serial.print("MG_GIGA INITIALIZED ok=");Serial.print(initialized?1:0);
  Serial.print(" filesystem_rc=");Serial.print(rc);
  Serial.print(" protected_unchanged=");Serial.println(protectedOK?1:0);
}
void setup() {
  Serial.begin(115200);
  root=mbed::BlockDevice::get_default_instance();
  if(!root || root->init()!=0 || root->read(initialMBR,0,sizeof(initialMBR))!=0) return;
  userStart=(uint64_t)le32(initialMBR+446+2*16+8)*512;
  userSize=(uint64_t)le32(initialMBR+446+2*16+12)*512;
  if(!validateLayout()) return;
  bootCRC=bootFingerprint();
  uint64_t ws=(uint64_t)le32(initialMBR+446+8)*512,wn=(uint64_t)le32(initialMBR+446+12)*512;
  if(!wn || ws>root->size() || wn>root->size()-ws) return;
  ready=regionCRC(ws,wn,wifiCRC) && regionCRC(userStart,userSize,userCRC);
}
void loop() {
  while(Serial.available()) {
    int c=Serial.read();
    if(c=='\r') continue;
    if(c=='\n') {line[used]=0;command();memset(line,0,sizeof(line));used=0;overflow=false;}
    else if(used+1<sizeof(line)) line[used++]=c;
    else overflow=true;
  }
  delay(1);
}
