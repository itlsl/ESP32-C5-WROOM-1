idf_component_register(SRCS "task.c" "task_store.c" "task_sched.c" "arb.c" "task_lock.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bsp relay sensor freertos nvs_flash cjson)
