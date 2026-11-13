/* Infinite World port: game addresses -> host pointers (the guest's memory is not at host address 0 here). */
#ifndef PORT_ADDR_H
#define PORT_ADDR_H
#include <stdint.h>
uint8_t *gptr(uint32_t addr);
#define Port_Ptr(addr) ((void *)gptr((uint32_t)(addr)))
#define Port_Addr(p) (0u)
#endif
