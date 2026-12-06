// Everything the controller prints goes through log_out: it writes to Serial
// as before, and keeps the most recent lines in memory so the server can ask
// for them (the `log` command) when the controller isn't on a USB cable.
//
// Each kept line starts with "<line number> <millis> ". Line numbers count up
// from 1 at boot, so a reader can ask for only the lines after the last one it
// has. When the buffer is full, the oldest whole lines are dropped.
//
// Reads pass through to Serial, so log_out also serves as the serial console's
// stream and command replies over USB are kept too.
#ifndef _LOG_OUT_H_INCLUDED_
#define _LOG_OUT_H_INCLUDED_

#include <Arduino.h>

class LogOut : public Stream {
public:
  static const size_t capacity = 6144;

  int available() override { return Serial.available(); }
  int read() override { return Serial.read(); }
  int peek() override { return Serial.peek(); }
  void flush() override { Serial.flush(); }

  size_t write(uint8_t c) override {
    Serial.write(c);
    portENTER_CRITICAL(&lock);
    keep(c);
    portEXIT_CRITICAL(&lock);
    return 1;
  }

  size_t write(const uint8_t * buffer, size_t size) override {
    Serial.write(buffer, size);
    portENTER_CRITICAL(&lock);
    for(size_t i = 0; i < size; ++i) {
      keep(buffer[i]);
    }
    portEXIT_CRITICAL(&lock);
    return size;
  }

  // The kept lines numbered after after_line, oldest first. Copied out under
  // the lock, so printing the result (which may come back here) is safe.
  String lines_after(uint32_t after_line) {
    String out;
    portENTER_CRITICAL(&lock);
    size_t i = tail;
    while(i != head) {
      // read the line number at the start of this line
      uint32_t n = 0;
      size_t j = i;
      while(j != head && ring[j] >= '0' && ring[j] <= '9') {
        n = n * 10 + (ring[j] - '0');
        j = next(j);
      }
      bool wanted = n > after_line;
      while(i != head) {
        char c = ring[i];
        i = next(i);
        if(wanted) out += c;
        if(c == '\n') break;
      }
    }
    portEXIT_CRITICAL(&lock);
    return out;
  }

  uint32_t last_line() { return line_number; }

private:
  char ring[capacity];
  size_t head = 0;   // next byte to write
  size_t tail = 0;   // oldest byte kept
  bool at_line_start = true;
  uint32_t line_number = 0;
  portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

  size_t next(size_t i) { return (i + 1) % capacity; }

  void put(char c) {
    if(next(head) == tail) {
      // full: drop the oldest whole line
      while(tail != head) {
        char dropped = ring[tail];
        tail = next(tail);
        if(dropped == '\n') break;
      }
    }
    ring[head] = c;
    head = next(head);
  }

  void keep(uint8_t c) {
    if(c == '\r') return;
    if(at_line_start) {
      char prefix[24];
      snprintf(prefix, sizeof(prefix), "%u %lu ", (unsigned)++line_number, (unsigned long)millis());
      for(char * p = prefix; *p; ++p) put(*p);
      at_line_start = false;
    }
    put((char)c);
    if(c == '\n') at_line_start = true;
  }
};

LogOut log_out;

#endif // _LOG_OUT_H_INCLUDED_
