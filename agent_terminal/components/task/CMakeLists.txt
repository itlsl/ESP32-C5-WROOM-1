idf_component_register(SRCS "task.c" "task_store.c" "task_sched.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bsp relay sensor freertos nvs_flash cjson)
