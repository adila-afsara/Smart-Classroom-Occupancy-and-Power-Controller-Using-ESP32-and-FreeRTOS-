# Smart Classroom Occupancy and Power Controller Using ESP32 and FreeRTOS

# Introduction: 
The efficient use of electricity in classrooms and laboratories is an important concern, as lights 
may remain switched on even when rooms are empty, leading to unnecessary energy consumption. 
This project proposes a Smart Classroom Occupancy and Power Controller using ESP32 and 
FreeRTOS. IR sensors will detect people entering and leaving the classroom and maintain an 
occupancy count. Based on the count, the system will automatically turn the lighting on when the 
room is occupied and off when it is empty. 
The project will also demonstrate key Operating System concepts, including multitasking, task 
scheduling and priority management, and synchronization using queues and mutexes, through the 
implementation of multiple tasks in an embedded system. 
# Project Description: 
The proposed system will use an ESP32 microcontroller connected to two IR sensors positioned 
at the classroom entrance. By detecting the sequence in which the sensors are triggered, the system 
will determine whether a person is entering or leaving the classroom. The occupancy count will 
be updated accordingly. 
When the occupancy count is greater than zero, the system will turn on the classroom lighting 
indicator. When the occupancy count reaches zero, the lighting indicator will turn off. LEDs will 
be used to represent the lighting system in the prototype, providing a safe and simple demonstration 
of automatic power control. 
The system will be implemented using FreeRTOS, where different operations will be assigned to 
separate tasks. Sensor events will be communicated through a queue, and mutex synchronization 
will be used to protect shared data. Task scheduling and priority management will also be 
demonstrated through task execution and monitoring. 
The occupancy count, room status, lighting status, and task activity will be observed through the 
Arduino IDE Serial Monitor. The system will be tested using simulated entry and exit events to 
verify occupancy counting, automatic control, and the proper operation of the implemented OS 
concepts. 
