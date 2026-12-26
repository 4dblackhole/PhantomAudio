#pragma once

// What a WASAPI exclusive stream works out without its device: the formats it asks for, the period it opens with, and
// the periods that went unanswered, against a simulated device that knows them.
int TestExclusiveOutput();
