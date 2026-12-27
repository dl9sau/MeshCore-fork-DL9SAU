#include "IdentityStore.h"
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
#include <Arduino.h>
#endif

bool IdentityStore::load(const char *name, mesh::LocalIdentity& id) {
  bool loaded = false;
  char filename[40];
  sprintf(filename, "%s/%s.id", _dir, name);
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  Serial.print("\r\n# [T1000-E diag] IS1 pre exists "); Serial.println(filename); Serial.flush();
#endif
  if (_fs->exists(filename)) {
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
    Serial.println("# [T1000-E diag] IS2 exists=y"); Serial.flush();
#endif
#if defined(RP2040_PLATFORM)
    File file = _fs->open(filename, "r");
#else
    File file = _fs->open(filename);
#endif
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
    Serial.println("# [T1000-E diag] IS3 post open"); Serial.flush();
#endif
    if (file) {
      loaded = id.readFrom(file);
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
      Serial.print("# [T1000-E diag] IS4 post readFrom loaded="); Serial.println(loaded ? "y" : "n"); Serial.flush();
#endif
      file.close();
    }
  }
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  Serial.print("# [T1000-E diag] IS5 return loaded="); Serial.println(loaded ? "y" : "n"); Serial.flush();
#endif
  return loaded;
}

bool IdentityStore::load(const char *name, mesh::LocalIdentity& id, char display_name[], int max_name_sz) {
  bool loaded = false;
  char filename[40];
  sprintf(filename, "%s/%s.id", _dir, name);
  if (_fs->exists(filename)) {
#if defined(RP2040_PLATFORM)
    File file = _fs->open(filename, "r");
#else
    File file = _fs->open(filename);
#endif
    if (file) {
      loaded = id.readFrom(file);

      int n = max_name_sz;   // up to 32 bytes
      if (n > 32) n = 32;
      file.read((uint8_t *) display_name, n);
      display_name[n - 1] = 0;  // ensure null terminator

      file.close();
    }
  }
  return loaded;
}

bool IdentityStore::save(const char *name, const mesh::LocalIdentity& id) {
  char filename[40];
  sprintf(filename, "%s/%s.id", _dir, name);

#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  Serial.print("\r\n# [T1000-E diag] IS6 pre remove "); Serial.println(filename); Serial.flush();
#endif
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  _fs->remove(filename);
#endif
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  Serial.println("# [T1000-E diag] IS7 post remove"); Serial.flush();
#endif
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  File file = _fs->open(filename, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  File file = _fs->open(filename, "w");
#else
  File file = _fs->open(filename, "w", true);
#endif
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  Serial.println("# [T1000-E diag] IS8 post open-write"); Serial.flush();
#endif
  if (file) {
    bool success = id.writeTo(file);
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
    Serial.print("# [T1000-E diag] IS9 post writeTo success="); Serial.println(success ? "y" : "n"); Serial.flush();
#endif
    file.close();
    MESH_DEBUG_PRINTLN("IdentityStore::save() write - %s", success ? "OK" : "Err");
    return true;
  }
  MESH_DEBUG_PRINTLN("IdentityStore::save() failed");
  return false;
}

bool IdentityStore::save(const char *name, const mesh::LocalIdentity& id, const char display_name[]) {
  char filename[40];
  sprintf(filename, "%s/%s.id", _dir, name);

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  _fs->remove(filename);
  File file = _fs->open(filename, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  File file = _fs->open(filename, "w");
#else
  File file = _fs->open(filename, "w", true);
#endif
  if (file) {
    id.writeTo(file);

    uint8_t tmp[32];
    memset(tmp, 0, sizeof(tmp));
    int n = strlen(display_name);
    if (n > sizeof(tmp)-1) n = sizeof(tmp)-1;
    memcpy(tmp, display_name, n);
    file.write(tmp, sizeof(tmp));

    file.close();
    return true;
  }
  return false;
}
