#include <assert.h>
#include <stdio.h>

#include "vkr_device.h"
#include "vkr_queue.h"
#include "vkr_device_memory.h"

void vkr_log(const char *format, ...)
{
   (void)format;
}

void vkr_context_free_object(struct hash_entry *entry)
{
   free(entry->data);
}

void vkr_device_memory_release(struct vkr_device_memory *memory)
{
   (void)memory;
   abort();
}

void vkr_queue_destroy(struct vkr_context *context, struct vkr_queue *queue)
{
   (void)context;
   (void)queue;
   abort();
}

int main(void)
{
   for (unsigned count = 0; count <= 32; count++) {
      struct vkr_context context = {0};
      mtx_init(&context.object_mutex, mtx_plain);
      context.object_table = _mesa_hash_table_create(
         NULL, _mesa_hash_uint, _mesa_key_uint_equal);
      assert(context.object_table);
      struct list_head devices;
      list_inithead(&devices);
      struct vkr_device *device = calloc(1, sizeof(*device));
      assert(device);
      device->base.id = 1;
      device->base.type = VK_OBJECT_TYPE_DEVICE;
      list_add(&device->base.track_head, &devices);
      list_inithead(&device->objects);
      list_inithead(&device->queues);
      list_inithead(&device->free_syncs);
      mtx_init(&device->object_mutex, mtx_plain);
      mtx_init(&device->free_sync_mutex, mtx_plain);
      vkr_context_add_object(&context, &device->base);
      for (unsigned index = 0; index < count; index++) {
         struct vkr_object *object = calloc(1, sizeof(*object));
         assert(object);
         object->id = index + 2;
         object->type = VK_OBJECT_TYPE_BUFFER;
         vkr_device_add_object(&context, device, object);
      }
      vkr_device_destroy(&context, device, false);
      assert(list_is_empty(&devices));
      assert(context.object_table->entries == 0);
      _mesa_hash_table_destroy(context.object_table, NULL);
      mtx_destroy(&context.object_mutex);
   }
   puts("PASS: Venus teardown with 0..32 live objects");
   return 0;
}
