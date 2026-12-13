#include "seismic_data_util.h"
#include "declaration_of_paramters.h"
#include <stdlib.h>
#include "net_utils_ls.h"

uint32_t seismic_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    while (len--) {
        crc ^= *data++;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xEDB88320U & (-(int32_t)(crc & 1U)));
    }
    return ~crc;
}


typedef struct seismic_data_packet seismic_data_packet;
typedef struct seismic_data_queue seismic_data_queue;

struct seismic_data_packet {
    uint8_t *data; // pointer to the data
    struct seismic_data_packet *prev; // the next element of the queue
};

struct seismic_data_queue {
    seismic_data_packet *end; // the end of the queue
    seismic_data_packet *first; // defined the first element - we need to 1. delete it when sent, 2. add higher priority data to the front of the queue
    seismic_data_packet *current; // the current element of the queue, used to keep track of the current element
};


void new_seismic_data(seismic_data **head, u16 *data)
{   
    
    int size_of_data = sizeof(data); // calculate the size of the data
    int array_length = size_of_data/sizeof(u16);
    
    seismic_data *new_data = (seismic_data *)malloc(sizeof(seismic_data));
    new_data->data = (uint16_t *)malloc(size_of_data); // allocate memory for the data

    for (int i = 0; i < array_length; i++)
    {
        new_data->data[i] = data[i]; // copy the data to the new element
    }
    new_data->next = *head;
    *head = new_data;
}

// assign the data to the current element of the queue
void set_data(seismic_data *head, int data[])
{
        for(int i = 0; i < 1000; i++)
        {
            head->data[i] = data[i];
        }
}

// delete the first element of the queue
void delete_seismic_data(seismic_data **head)
{
    seismic_data *current = *head;
    seismic_data *next;

    next = current->next;
    free(current);
    current = next;

    *head = current;
}
