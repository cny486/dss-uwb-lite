#ifndef _SDU_H_
#define _SDU_H_


#include <stdint.h>
#include <stddef.h>

/* CRC-32/ISO-HDLC, shared by SD upload and STS3 status frames. */
uint32_t seismic_crc32(const uint8_t *data, size_t len);
//#include "declaration_of_parameters.h"

typedef struct seismic_data seismic_data;

struct seismic_data
{   
    uint16_t *data;
    seismic_data *first;
    seismic_data *next;
    seismic_data *current;
    seismic_data *end;
};

void new_seismic_data(seismic_data **head, uint16_t *data);

// assign the data to the current element of the queue
void set_data(seismic_data *head, int data[]);

// delete the first element of the queue
void delete_seismic_data(seismic_data **head);

#endif

